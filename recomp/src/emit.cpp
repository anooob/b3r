// AArch64 (ARMv8.0-A, A64) -> C emitter.
//
// Each emit_* handles one top-level encoding group and returns false for
// encodings it does not support yet; the caller then emits a runtime trap.
#include "emit.hpp"

#include <bit>
#include <format>

#include "emit_util.hpp"

namespace b3 {
using namespace util;
namespace {

std::string shifted(bool sf, int rm, int type, int amt) {
    std::string v = R(sf, rm);
    if (amt == 0) return v;
    switch (type) {
    case 0: return std::format("(({})({} << {}))", UT(sf), v, amt);
    case 1: return std::format("({} >> {})", v, amt);
    case 2: return std::format("(({})(({})({}) >> {}))", UT(sf), ST(sf), v, amt);
    default: return std::format("ror{}({}, {})", BITS(sf), v, amt);
    }
}

std::string extended(int rm, int option, int sh) {
    static const char* casts[8] = {"(uint64_t)(uint8_t)", "(uint64_t)(uint16_t)", "(uint64_t)(uint32_t)", "",
                                   "(uint64_t)(int64_t)(int8_t)", "(uint64_t)(int64_t)(int16_t)",
                                   "(uint64_t)(int64_t)(int32_t)", ""};
    std::string v = std::format("({}{})", casts[option], X(rm));
    return sh ? std::format("({} << {})", v, sh) : v;
}

bool decode_bitmask(int N, int imms, int immr, bool sf, uint64_t& out) {
    unsigned v = ((unsigned)N << 6) | (~(unsigned)imms & 0x3F);
    if (!v) return false;
    int len = 31 - std::countl_zero(v);
    if (len < 1 || (!sf && N)) return false;
    int levels = (1 << len) - 1;
    int S = imms & levels, Rr = immr & levels;
    if (S == levels) return false;
    int esize = 1 << len;
    uint64_t welem = ones(S + 1), emask = ones(esize);
    uint64_t elem = Rr ? (((welem >> Rr) | (welem << (esize - Rr))) & emask) : welem;
    uint64_t r = 0;
    for (int i = 0; i < 64; i += esize) r |= elem << i;
    out = sf ? r : (r & 0xFFFFFFFFull);
    return true;
}

// System register keys: o0:op1:CRn:CRm:op2 (15 bits)
constexpr uint32_t SR_NZCV = 0x5A10, SR_FPCR = 0x5A20, SR_FPSR = 0x5A21, SR_DCZID = 0x5807,
                   SR_TPIDR = 0x5E82, SR_TPIDRRO = 0x5E83, SR_CNTFRQ = 0x5F00, SR_CNTPCT = 0x5F01,
                   SR_CNTVCT = 0x5F02;

}  // namespace

std::string fn_name(uint64_t a) { return std::format("f_{:X}", a); }
std::string label_name(uint64_t a) { return std::format("L_{:X}", a); }

Flow flow_of(uint32_t w, uint64_t pc) {
    Flow f;
    if ((w & 0x7C000000) == 0x14000000) {
        f.kind = (w >> 31) ? Flow::Call : Flow::Jump;
        f.target = pc + ((uint64_t)sext(w & 0x3FFFFFF, 26) << 2);
    } else if ((w & 0xFF000010) == 0x54000000 || (w & 0x7E000000) == 0x34000000) {
        f.kind = Flow::CondJump;
        f.target = pc + ((uint64_t)sext((w >> 5) & 0x7FFFF, 19) << 2);
    } else if ((w & 0x7E000000) == 0x36000000) {
        f.kind = Flow::CondJump;
        f.target = pc + ((uint64_t)sext((w >> 5) & 0x3FFF, 14) << 2);
    } else if ((w & 0xFFFFFC1F) == 0xD61F0000) {
        f.kind = Flow::IndirectJump;
    } else if ((w & 0xFFFFFC1F) == 0xD63F0000) {
        f.kind = Flow::IndirectCall;
    } else if ((w & 0xFFFFFC1F) == 0xD65F0000) {
        f.kind = ((w >> 5) & 31) == 30 ? Flow::Return : Flow::IndirectJump;
    } else if ((w & 0xFFE0001F) == 0xD4200000 || w == 0xE7FFDEFE) {
        f.kind = Flow::Stop;
    }
    return f;
}

std::string Emitter::jump_to(uint64_t t) const {
    if (t >= fstart && t < fend) return std::format("goto {};", label_name(t));
    if (is_function && is_function(t)) return std::format("{{ {}(c); return; }}", fn_name(t));
    return std::format("{{ rt_dispatch(c, {}); return; }}", hex(t));
}

std::string Emitter::call_to(uint64_t t, uint64_t ret) const {
    std::string s = is_function && is_function(t) ? std::format("c->x[30] = {}; {}(c);", hex(ret), fn_name(t))
                                                  : std::format("c->x[30] = {}; rt_call(c, {});", hex(ret), hex(t));
    return check_calls ? std::format("{{ B3_CHECK_BEGIN {} B3_CHECK_END({}, {}) }}", s, hex(t), hex(ret)) : s;
}

std::string Emitter::indirect_jump(const std::string& e) const {
    if (all_labels) return std::format("{{ ij = {}; goto b3_ij; }}", e);
    return std::format("{{ rt_dispatch(c, {}); return; }}", e);
}

bool Emitter::emit(uint32_t w, uint64_t pc) {
    bool ok = false;
    uint32_t op0 = (w >> 25) & 0xF;
    if (w == 0xE7FFDEFE) {
        line(std::format("rt_brk(c, 0xDEFE, {}); return;", hex(pc)));
        return true;
    }
    if ((op0 & 0b1110) == 0b1000) ok = emit_dp_imm(w, pc);
    else if ((op0 & 0b1110) == 0b1010) ok = emit_branch_sys(w, pc);
    else if ((op0 & 0b0101) == 0b0100) ok = emit_ldst(w, pc);
    else if ((op0 & 0b0111) == 0b0101) ok = emit_dp_reg(w, pc);
    else if ((op0 & 0b0111) == 0b0111) {
        if ((w & 0x5F000000) == 0x1E000000 || (w & 0xFF000000) == 0x1F000000) ok = emit_fp(w, pc);
        else ok = emit_simd(w, pc);
    }
    if (!ok) line(std::format("rt_unimpl(c, {}, {}); return;", hex(pc), hex32(w)));
    return ok;
}

// ------------------------------------------------------------------ data processing (immediate)
bool Emitter::emit_dp_imm(uint32_t w, uint64_t pc) {
    bool sf = w >> 31;
    int rd = w & 31, rn = (w >> 5) & 31;
    switch ((w >> 23) & 7) {
    case 0:
    case 1: {  // ADR / ADRP
        int64_t imm = sext((((w >> 5) & 0x7FFFF) << 2) | ((w >> 29) & 3), 21);
        uint64_t v = (w >> 31) ? (pc & ~0xFFFull) + ((uint64_t)imm << 12) : pc + (uint64_t)imm;
        line(setR(true, rd, hex(v)));
        return true;
    }
    case 2: {  // ADD/ADDS/SUB/SUBS (immediate)
        bool sub = (w >> 30) & 1, S = (w >> 29) & 1;
        uint64_t imm = (w >> 10) & 0xFFF;
        if ((w >> 22) & 1) imm <<= 12;
        std::string a = RS(sf, rn);
        if (S) {
            uint64_t b = sub ? ~imm : imm;
            line(setR(sf, rd, std::format("adds{}(c, {}, {}, {})", BITS(sf), a, K(sf, b), sub ? 1 : 0)));
        } else {
            line(setRS(sf, rd, std::format("{} {} {}", a, sub ? '-' : '+', K(sf, imm))));
        }
        return true;
    }
    case 4: {  // logical (immediate)
        int opc = (w >> 29) & 3;
        uint64_t m;
        if (!decode_bitmask((w >> 22) & 1, (w >> 10) & 0x3F, (w >> 16) & 0x3F, sf, m)) return false;
        std::string a = R(sf, rn), k = K(sf, m);
        switch (opc) {
        case 0: line(setRS(sf, rd, std::format("{} & {}", a, k))); break;
        case 1: line(setRS(sf, rd, std::format("{} | {}", a, k))); break;
        case 2: line(setRS(sf, rd, std::format("{} ^ {}", a, k))); break;
        default: line(setR(sf, rd, std::format("nz{}(c, ({})({} & {}))", BITS(sf), UT(sf), a, k))); break;
        }
        return true;
    }
    case 5: {  // MOVN / MOVZ / MOVK
        int opc = (w >> 29) & 3, hw = (w >> 21) & 3;
        if (!sf && hw > 1) return false;
        uint64_t imm = (uint64_t)((w >> 5) & 0xFFFF) << (16 * hw);
        if (opc == 0) line(setR(sf, rd, K(sf, ~imm)));
        else if (opc == 2) line(setR(sf, rd, K(sf, imm)));
        else if (opc == 3) {
            uint64_t mask = ~(0xFFFFull << (16 * hw));
            line(setR(sf, rd, std::format("({} & {}) | {}", R(sf, rd), K(sf, mask), K(sf, imm))));
        } else return false;
        return true;
    }
    case 6: {  // SBFM / BFM / UBFM
        int opc = (w >> 29) & 3, N = (w >> 22) & 1, immr = (w >> 16) & 0x3F, imms = (w >> 10) & 0x3F;
        int B = BITS(sf);
        if (N != (int)sf || opc == 3 || (!sf && (immr > 31 || imms > 31))) return false;
        const char* U = UT(sf);
        const char* S = ST(sf);
        std::string src = R(sf, rn), e;
        auto sx = [&](const std::string& v, int width) {
            int k = B - width;
            return std::format("(({})(({})(({})({}) << {}) >> {}))", U, S, U, v, k, k);
        };
        if (opc == 2) {  // UBFM
            if (imms >= immr) e = std::format("(({} >> {}) & {})", src, immr, K(sf, ones(imms - immr + 1)));
            else e = std::format("(({})(({} & {}) << {}))", U, src, K(sf, ones(imms + 1)), B - immr);
        } else if (opc == 0) {  // SBFM
            if (imms >= immr) e = sx(std::format("{} >> {}", src, immr), imms - immr + 1);
            else e = std::format("(({})({} << {}))", U, sx(src, imms + 1), B - immr);
        } else {  // BFM
            std::string dst = R(sf, rd);
            if (imms >= immr) {
                int wd = imms - immr + 1;
                e = std::format("(({} & {}) | (({} >> {}) & {}))", dst, K(sf, ~ones(wd)), src, immr, K(sf, ones(wd)));
            } else {
                int wd = imms + 1, sh = B - immr;
                uint64_t m2 = (ones(wd) << sh) & ones(B);
                e = std::format("(({} & {}) | (({})({} & {}) << {}))", dst, K(sf, ~m2), U, src, K(sf, ones(wd)), sh);
            }
        }
        line(setR(sf, rd, e));
        return true;
    }
    case 7: {  // EXTR
        int N = (w >> 22) & 1, rm = (w >> 16) & 31, lsb = (w >> 10) & 0x3F;
        if (N != (int)sf || ((w >> 21) & 1) || (!sf && lsb > 31)) return false;
        if (lsb == 0) line(setR(sf, rd, R(sf, rm)));
        else line(setR(sf, rd, std::format("({} >> {}) | ({})({} << {})", R(sf, rm), lsb, UT(sf), R(sf, rn), BITS(sf) - lsb)));
        return true;
    }
    }
    return false;
}

// ------------------------------------------------------------------ branches, exceptions, system
bool Emitter::emit_branch_sys(uint32_t w, uint64_t pc) {
    int rt = w & 31, rn = (w >> 5) & 31;
    Flow f = flow_of(w, pc);
    if ((w & 0x7C000000) == 0x14000000) {
        // `bl` over an inline data word (PC-relative data trick, used by rtld): the callee uses x30 as
        // a data pointer and never returns to pc+4, so control leaves here. The word is a small signed
        // offset, which is no valid instruction; an ordinary call to a function that merely starts 8
        // bytes further on is followed by one.
        const uint32_t next = word ? word(pc + 4) : 0;
        if (f.kind == Flow::Call && f.target == pc + 8 && ((next >> 25) == 0 || (next >> 16) == 0xFFFF)) {
            line(call_to(f.target, pc + 4) + " return;");
            return true;
        }
        line(f.kind == Flow::Call ? call_to(f.target, pc + 4) : jump_to(f.target));
        return true;
    }
    if ((w & 0xFF000010) == 0x54000000) {
        line(std::format("if (b3_cond(c, {})) {}", w & 15, jump_to(f.target)));
        return true;
    }
    if ((w & 0x7E000000) == 0x34000000) {
        bool sf = w >> 31;
        line(std::format("if ({} {} 0) {}", R(sf, rt), ((w >> 24) & 1) ? "!=" : "==", jump_to(f.target)));
        return true;
    }
    if ((w & 0x7E000000) == 0x36000000) {
        int bit = (int)(((w >> 31) << 5) | ((w >> 19) & 31));
        line(std::format("if ((({} >> {}) & 1) {} 0) {}", X(rt), bit, ((w >> 24) & 1) ? "!=" : "==", jump_to(f.target)));
        return true;
    }
    if ((w & 0xFFFFFC1F) == 0xD61F0000) {
        if (jump_tables) {
            auto it = jump_tables->find(pc);
            if (it != jump_tables->end()) {
                std::string s = std::format("switch ({}) {{", X(rn));
                for (uint64_t t : it->second) s += std::format(" case {}: goto {};", hex(t), label_name(t));
                line(s + std::format(" default: rt_dispatch(c, {}); return; }}", X(rn)));
                return true;
            }
        }
        line(indirect_jump(X(rn)));
        return true;
    }
    if ((w & 0xFFFFFC1F) == 0xD63F0000) {
        if (check_calls)
            line(std::format("{{ uint64_t t = {}; B3_CHECK_BEGIN c->x[30] = {}; rt_call(c, t); B3_CHECK_END(t, {}) }}", X(rn),
                             hex(pc + 4), hex(pc + 4)));
        else
            line(std::format("{{ uint64_t t = {}; c->x[30] = {}; rt_call(c, t); }}", X(rn), hex(pc + 4)));
        return true;
    }
    if ((w & 0xFFFFFC1F) == 0xD65F0000) {
        if (rn == 30) line("return;");
        else line(indirect_jump(X(rn)));
        return true;
    }
    if ((w & 0xFFE0001F) == 0xD4000001) {
        line(std::format("rt_svc(c, {}, {});", (w >> 5) & 0xFFFF, hex(pc)));
        return true;
    }
    if ((w & 0xFFE0001F) == 0xD4200000) {
        line(std::format("rt_brk(c, {}, {}); return;", (w >> 5) & 0xFFFF, hex(pc)));
        return true;
    }
    if ((w & 0xFFFFF01F) == 0xD503201F) return true;  // HINT (NOP, YIELD, ...)
    if ((w & 0xFFFFF0FF) == 0xD503305F) { line("c->excl_valid = 0;"); return true; }  // CLREX
    if ((w & 0xFFFFF0FF) == 0xD50330BF || (w & 0xFFFFF0FF) == 0xD503309F) {           // DMB / DSB
        line("__atomic_thread_fence(__ATOMIC_SEQ_CST);");
        return true;
    }
    if ((w & 0xFFFFF0FF) == 0xD50330DF) return true;  // ISB
    if ((w & 0xFFF00000) == 0xD5300000) {             // MRS
        uint32_t key = (w >> 5) & 0x7FFF;
        std::string v;
        switch (key) {
        case SR_TPIDR: v = "c->tpidr"; break;
        case SR_TPIDRRO: v = "c->tpidrro"; break;
        case SR_CNTPCT:
        case SR_CNTVCT: v = "rt_cntpct(c)"; break;
        case SR_CNTFRQ: v = "19200000ull"; break;
        case SR_FPCR: v = "(uint64_t)c->fpcr"; break;
        case SR_FPSR: v = "(uint64_t)c->fpsr"; break;
        case SR_NZCV: v = "((uint64_t)getnzcv(c) << 28)"; break;
        case SR_DCZID: v = "4ull"; break;
        default: v = std::format("rt_sysreg_read(c, {}, {})", hex32(key), hex(pc)); break;
        }
        line(setR(true, rt, v));
        return true;
    }
    if ((w & 0xFFF00000) == 0xD5100000) {  // MSR (register)
        uint32_t key = (w >> 5) & 0x7FFF;
        switch (key) {
        case SR_TPIDR: line(std::format("c->tpidr = {};", X(rt))); break;
        case SR_FPCR: line(std::format("c->fpcr = (uint32_t){};", X(rt))); break;
        case SR_FPSR: line(std::format("c->fpsr = (uint32_t){};", X(rt))); break;
        case SR_NZCV: line(std::format("setnzcv(c, (unsigned)({} >> 28));", X(rt))); break;
        default: line(std::format("rt_sysreg_write(c, {}, {}, {});", hex32(key), X(rt), hex(pc))); break;
        }
        return true;
    }
    if ((w & 0xFFF80000) == 0xD5080000) {  // SYS: cache maintenance
        int op1 = (w >> 16) & 7, crn = (w >> 12) & 15, crm = (w >> 8) & 15, op2 = (w >> 5) & 7;
        if (op1 == 3 && crn == 7 && crm == 4 && op2 == 1) {  // DC ZVA
            line(std::format("memset(B3_P({} & ~63ull), 0, 64);", X(rt)));
            return true;
        }
        if (crn == 7) return true;  // other DC / IC operations: no effect on a coherent host
        return false;
    }
    return false;
}

// ------------------------------------------------------------------ loads and stores
bool Emitter::emit_ldst(uint32_t w, uint64_t pc) {
    int rt = w & 31, rn = (w >> 5) & 31;
    std::string base = XS(rn);

    // Load/store exclusive and load-acquire/store-release
    if ((w & 0x3F000000) == 0x08000000) {
        int size = w >> 30, o2 = (w >> 23) & 1, L = (w >> 22) & 1, o1 = (w >> 21) & 1, rs = (w >> 16) & 31;
        int rt2 = (w >> 10) & 31, bytes = 1 << size;
        const char* T = mem_t(bytes);
        if (!o2 && !o1) {
            if (L)
                line(std::format("{{ uint64_t a = {}; {} v = __atomic_load_n(({}*)B3_P(a), __ATOMIC_SEQ_CST); "
                                 "c->excl_addr = a; c->excl_val = v; c->excl_valid = 1; {} }}",
                                 base, T, T, setR(true, rt, "v")));
            else
                line(std::format("{{ uint64_t a = {}; {} e = ({})c->excl_val; int ok = c->excl_valid && "
                                 "c->excl_addr == a && B3_CAS({}, a, &e, ({}){}); c->excl_valid = 0; {} }}",
                                 base, T, T, T, T, X(rt), setR(false, rs, "ok ? 0u : 1u")));
            return true;
        }
        if (!o2 && o1) {
            if (size == 2) {
                if (L)
                    line(std::format("{{ uint64_t a = {}; uint64_t v = __atomic_load_n((uint64_t*)B3_P(a), __ATOMIC_SEQ_CST); "
                                     "c->excl_addr = a; c->excl_val = v; c->excl_valid = 1; {} {} }}",
                                     base, setR(true, rt, "(uint32_t)v"), setR(true, rt2, "v >> 32")));
                else
                    line(std::format("{{ uint64_t a = {}; uint64_t e = c->excl_val; uint64_t d = (uint64_t){} | ((uint64_t){} << 32); "
                                     "int ok = c->excl_valid && c->excl_addr == a && B3_CAS(uint64_t, a, &e, d); "
                                     "c->excl_valid = 0; {} }}",
                                     base, W(rt), W(rt2), setR(false, rs, "ok ? 0u : 1u")));
                return true;
            }
            if (size == 3) {
                if (L)
                    line(std::format("{{ uint64_t a = {}; unsigned __int128 v = __atomic_load_n((unsigned __int128*)B3_P(a), __ATOMIC_SEQ_CST); "
                                     "c->excl_addr = a; c->excl_val = (uint64_t)v; c->excl_val2 = (uint64_t)(v >> 64); "
                                     "c->excl_valid = 1; {} {} }}",
                                     base, setR(true, rt, "(uint64_t)v"), setR(true, rt2, "(uint64_t)(v >> 64)")));
                else
                    line(std::format("{{ uint64_t a = {}; unsigned __int128 e = c->excl_val | ((unsigned __int128)c->excl_val2 << 64); "
                                     "unsigned __int128 d = {} | ((unsigned __int128){} << 64); "
                                     "int ok = c->excl_valid && c->excl_addr == a && B3_CAS(unsigned __int128, a, &e, d); "
                                     "c->excl_valid = 0; {} }}",
                                     base, X(rt), X(rt2), setR(false, rs, "ok ? 0u : 1u")));
                return true;
            }
            return false;
        }
        if (o2 && !o1) {  // LDAR / STLR (and LDLAR / STLLR)
            if (L) line(setR(true, rt, std::format("__atomic_load_n(({}*)B3_P({}), __ATOMIC_SEQ_CST)", T, base)));
            else line(std::format("__atomic_store_n(({}*)B3_P({}), ({}){}, __ATOMIC_SEQ_CST);", T, base, T, X(rt)));
            return true;
        }
        return false;  // CAS (ARMv8.1)
    }

    // Load register (literal)
    if ((w & 0x3B000000) == 0x18000000) {
        int opc = w >> 30;
        bool V = (w >> 26) & 1;
        std::string a = hex(pc + ((uint64_t)sext((w >> 5) & 0x7FFFF, 19) << 2));
        if (!V) {
            if (opc == 0) line(setR(true, rt, std::format("ld32(c, {})", a)));
            else if (opc == 1) line(setR(true, rt, std::format("ld64(c, {})", a)));
            else if (opc == 2) line(setR(true, rt, std::format("(uint64_t)(int64_t)(int32_t)ld32(c, {})", a)));
            return true;  // opc 3: PRFM
        }
        if (opc == 3) return false;
        line(std::format("c->v[{}] = ldv(c, {}, {});", rt, a, 4 << opc));
        return true;
    }

    // Load/store pair
    if ((w & 0x3A000000) == 0x28000000) {
        int opc = w >> 30, type = (w >> 23) & 3, L = (w >> 22) & 1, rt2 = (w >> 10) & 31;
        bool V = (w >> 26) & 1, sgn = false;
        int scale;
        if (!V) {
            if (opc == 0) scale = 2;
            else if (opc == 1) { if (!L) return false; scale = 2; sgn = true; }
            else if (opc == 2) scale = 3;
            else return false;
        } else {
            if (opc == 3) return false;
            scale = 2 + opc;
        }
        int bytes = 1 << scale;
        int64_t off = sext((w >> 15) & 0x7F, 7) * bytes;
        std::string addr = type == 1 ? base : std::format("{} + {}", base, hex((uint64_t)off));
        std::string body;
        if (L) {
            if (V) {
                body = std::format("V128 v1 = ldv(c, a, {0}), v2 = ldv(c, a + {0}, {0}); c->v[{1}] = v1; c->v[{2}] = v2;", bytes, rt, rt2);
            } else {
                const char* ld = scale == 3 ? "ld64" : "ld32";
                std::string cv = sgn ? "(uint64_t)(int64_t)(int32_t)" : "";
                body = std::format("uint64_t v1 = {0}{1}(c, a), v2 = {0}{1}(c, a + {2}); {3} {4}", cv, ld, bytes,
                                   setR(true, rt, "v1"), setR(true, rt2, "v2"));
            }
        } else {
            if (V) {
                body = std::format("stv(c, a, c->v[{1}], {0}); stv(c, a + {0}, c->v[{2}], {0});", bytes, rt, rt2);
            } else {
                const char* st = scale == 3 ? "st64" : "st32";
                const char* T = scale == 3 ? "uint64_t" : "uint32_t";
                body = std::format("{0}(c, a, ({1}){2}); {0}(c, a + {3}, ({1}){4});", st, T, X(rt), bytes, X(rt2));
            }
        }
        std::string wb;
        if (type == 1) wb = std::format(" {} = a + {};", base, hex((uint64_t)off));
        else if (type == 3) wb = std::format(" {} = a;", base);
        line(std::format("{{ uint64_t a = {}; {}{} }}", addr, body, wb));
        return true;
    }

    // Load/store register (immediate, unscaled, pre/post-indexed, register offset)
    if ((w & 0x3B000000) == 0x38000000 || (w & 0x3B000000) == 0x39000000) {
        int size = w >> 30, opc = (w >> 22) & 3;
        bool V = (w >> 26) & 1, unsigned_off = (w >> 24) & 1;
        int scale, sx = 0;
        bool load, prfm = false;
        if (!V) {
            scale = size;
            if (opc == 0) load = false;
            else if (opc == 1) load = true;
            else if (opc == 2) {
                if (size == 3) prfm = true;
                load = true;
                sx = 64;
            } else {
                if (size >= 2) return false;
                load = true;
                sx = 32;
            }
        } else {
            if (opc & 2) {
                if (size != 0) return false;
                scale = 4;
            } else scale = size;
            load = opc & 1;
        }
        int bytes = 1 << scale;

        std::string addr, wb;
        if (unsigned_off) {
            addr = std::format("{} + {}", base, hex((uint64_t)((w >> 10) & 0xFFF) << scale));
        } else if (!((w >> 21) & 1)) {
            uint64_t imm = (uint64_t)sext((w >> 12) & 0x1FF, 9);
            switch ((w >> 10) & 3) {
            case 1: addr = base; wb = std::format(" {} = a + {};", base, hex(imm)); break;
            case 3: addr = std::format("{} + {}", base, hex(imm)); wb = std::format(" {} = a;", base); break;
            default: addr = std::format("{} + {}", base, hex(imm)); break;
            }
        } else if (((w >> 10) & 3) == 2) {
            int option = (w >> 13) & 7, S = (w >> 12) & 1, rm = (w >> 16) & 31;
            if (!(option & 2)) return false;
            addr = std::format("{} + {}", base, extended(rm, option, S ? scale : 0));
        } else {
            return false;  // ARMv8.1 atomic memory operations
        }
        if (prfm) return true;

        std::string body;
        if (V) {
            body = load ? std::format("c->v[{}] = ldv(c, a, {});", rt, bytes) : std::format("stv(c, a, c->v[{}], {});", rt, bytes);
        } else if (load) {
            std::string v = std::format("ld{}(c, a)", bytes * 8);
            if (sx == 64) v = std::format("(uint64_t)(int64_t)(int{}_t){}", bytes * 8, v);
            else if (sx == 32) v = std::format("(uint32_t)(int32_t)(int{}_t){}", bytes * 8, v);
            body = setR(true, rt, v);
        } else {
            body = std::format("st{}(c, a, ({}){});", bytes * 8, mem_t(bytes), X(rt));
        }
        line(std::format("{{ uint64_t a = {}; {}{} }}", addr, body, wb));
        return true;
    }
    return emit_simd_ldst(w, pc);  // LD1/ST1/LD2... structure loads and stores
}

// ------------------------------------------------------------------ data processing (register)
bool Emitter::emit_dp_reg(uint32_t w, uint64_t pc) {
    (void)pc;
    bool sf = w >> 31;
    int rd = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31;
    const char* U = UT(sf);
    int B = BITS(sf);

    if ((w & 0x1F000000) == 0x0A000000) {  // logical (shifted register)
        int opc = (w >> 29) & 3, shift = (w >> 22) & 3, N = (w >> 21) & 1, imm6 = (w >> 10) & 0x3F;
        if (!sf && imm6 > 31) return false;
        std::string b = shifted(sf, rm, shift, imm6);
        if (N) b = std::format("(({})~{})", U, b);
        std::string a = R(sf, rn);
        switch (opc) {
        case 0: line(setR(sf, rd, std::format("{} & {}", a, b))); break;
        case 1: line(setR(sf, rd, std::format("{} | {}", a, b))); break;
        case 2: line(setR(sf, rd, std::format("{} ^ {}", a, b))); break;
        default: line(setR(sf, rd, std::format("nz{}(c, ({})({} & {}))", B, U, a, b))); break;
        }
        return true;
    }
    if ((w & 0x1F200000) == 0x0B000000) {  // add/sub (shifted register)
        int sub = (w >> 30) & 1, S = (w >> 29) & 1, shift = (w >> 22) & 3, imm6 = (w >> 10) & 0x3F;
        if (shift == 3 || (!sf && imm6 > 31)) return false;
        std::string b = shifted(sf, rm, shift, imm6), a = R(sf, rn);
        if (S) line(setR(sf, rd, std::format("adds{}(c, {}, {}, {})", B, a, sub ? std::format("({})~{}", U, b) : b, sub)));
        else line(setR(sf, rd, std::format("{} {} {}", a, sub ? '-' : '+', b)));
        return true;
    }
    if ((w & 0x1F200000) == 0x0B200000) {  // add/sub (extended register)
        int sub = (w >> 30) & 1, S = (w >> 29) & 1, option = (w >> 13) & 7, imm3 = (w >> 10) & 7;
        if (((w >> 22) & 3) || imm3 > 4) return false;
        std::string b = std::format("({}){}", U, extended(rm, option, imm3)), a = RS(sf, rn);
        if (S) line(setR(sf, rd, std::format("adds{}(c, {}, {}, {})", B, a, sub ? std::format("({})~{}", U, b) : b, sub)));
        else line(setRS(sf, rd, std::format("{} {} {}", a, sub ? '-' : '+', b)));
        return true;
    }
    if ((w & 0x1FE0FC00) == 0x1A000000) {  // ADC / ADCS / SBC / SBCS
        int sub = (w >> 30) & 1, S = (w >> 29) & 1;
        std::string a = R(sf, rn), b = sub ? std::format("({})~{}", U, R(sf, rm)) : R(sf, rm);
        if (S) line(setR(sf, rd, std::format("adds{}(c, {}, {}, c->c)", B, a, b)));
        else line(setR(sf, rd, std::format("{} + {} + c->c", a, b)));
        return true;
    }
    if ((w & 0x3FE00C10) == 0x3A400000 || (w & 0x3FE00C10) == 0x3A400800) {  // CCMN / CCMP
        int sub = (w >> 30) & 1, cond = (w >> 12) & 15, nzcv = w & 15;
        std::string b = ((w >> 11) & 1) ? K(sf, (uint64_t)rm) : R(sf, rm);
        if (sub) b = std::format("({})~{}", U, b);
        line(std::format("if (b3_cond(c, {})) (void)adds{}(c, {}, {}, {}); else setnzcv(c, {});", cond, B, R(sf, rn), b, sub, nzcv));
        return true;
    }
    if ((w & 0x3FE00000) == 0x1A800000) {  // CSEL / CSINC / CSINV / CSNEG
        int op = (w >> 30) & 1, op2 = (w >> 10) & 3, cond = (w >> 12) & 15;
        if (op2 > 1) return false;
        std::string b = R(sf, rm), alt;
        if (!op && !op2) alt = b;
        else if (!op) alt = std::format("({})({} + 1)", U, b);
        else if (!op2) alt = std::format("({})~{}", U, b);
        else alt = std::format("({})(0 - {})", U, b);
        line(setR(sf, rd, std::format("b3_cond(c, {}) ? ({}){} : {}", cond, U, R(sf, rn), alt)));
        return true;
    }
    if ((w & 0x7FFF0000) == 0x5AC00000) {  // data processing (1 source)
        std::string a = R(sf, rn);
        switch ((w >> 10) & 0x3F) {
        case 0: line(setR(sf, rd, std::format("rbit{}({})", B, a))); return true;
        case 1: line(setR(sf, rd, std::format("rev16_64({})", a))); return true;
        case 2: line(setR(sf, rd, sf ? std::format("rev32_64({})", a) : std::format("__builtin_bswap32({})", a))); return true;
        case 3: if (!sf) return false; line(setR(sf, rd, std::format("__builtin_bswap64({})", a))); return true;
        case 4: line(setR(sf, rd, std::format("clz{}({})", B, a))); return true;
        case 5: line(setR(sf, rd, std::format("cls{}({})", B, a))); return true;
        }
        return false;
    }
    if ((w & 0x7FE00000) == 0x1AC00000) {  // data processing (2 source)
        std::string a = R(sf, rn), b = R(sf, rm);
        int opcode = (w >> 10) & 0x3F;
        switch (opcode) {
        case 2: line(setR(sf, rd, std::format("udiv{}({}, {})", B, a, b))); return true;
        case 3: line(setR(sf, rd, std::format("sdiv{}({}, {})", B, a, b))); return true;
        case 8: line(setR(sf, rd, std::format("({})({} << ({} & {}))", U, a, b, B - 1))); return true;
        case 9: line(setR(sf, rd, std::format("{} >> ({} & {})", a, b, B - 1))); return true;
        case 10: line(setR(sf, rd, std::format("({})(({}){} >> ({} & {}))", U, ST(sf), a, b, B - 1))); return true;
        case 11: line(setR(sf, rd, std::format("ror{}({}, (unsigned){})", B, a, b))); return true;
        }
        if (opcode >= 16 && opcode <= 23) {
            int sz = opcode & 3;
            if ((sz == 3) != sf) return false;
            uint32_t poly = (opcode & 4) ? 0x82F63B78u : 0xEDB88320u;
            line(setR(false, rd, std::format("b3_crc32({}, {}, {}, {})", W(rn), sz == 3 ? X(rm) : W(rm), 1 << sz, hex32(poly))));
            return true;
        }
        return false;
    }
    if ((w & 0x1F000000) == 0x1B000000) {  // data processing (3 source)
        int op31 = (w >> 21) & 7, o0 = (w >> 15) & 1, ra = (w >> 10) & 31;
        if ((w >> 29) & 3) return false;
        char pm = o0 ? '-' : '+';
        switch (op31) {
        case 0:
            line(setR(sf, rd, std::format("{} {} ({})({} * {})", R(sf, ra), pm, U, R(sf, rn), R(sf, rm))));
            return true;
        case 1:
            if (!sf) return false;
            line(setR(true, rd, std::format("{} {} (uint64_t)((int64_t)(int32_t){} * (int64_t)(int32_t){})", X(ra), pm, W(rn), W(rm))));
            return true;
        case 2:
            if (!sf || o0) return false;
            line(setR(true, rd, std::format("smulh({}, {})", X(rn), X(rm))));
            return true;
        case 5:
            if (!sf) return false;
            line(setR(true, rd, std::format("{} {} (uint64_t){} * (uint64_t){}", X(ra), pm, W(rn), W(rm))));
            return true;
        case 6:
            if (!sf || o0) return false;
            line(setR(true, rd, std::format("umulh({}, {})", X(rn), X(rm))));
            return true;
        }
        return false;
    }
    return false;
}

// ------------------------------------------------------------------ scalar floating point
bool Emitter::emit_fp(uint32_t w, uint64_t pc) {
    (void)pc;
    int type = (w >> 22) & 3, rd = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31;
    bool dbl = type == 1;
    const char* T = dbl ? "fd[0]" : "f[0]";
    const char* setT = dbl ? "setd" : "setf";
    const char* sfx = dbl ? "d" : "f";
    auto Vn = [&](int r) { return std::format("c->v[{}].{}", r, T); };
    static const int frint_mode[4] = {0, 1, 2, 3};

    if ((w & 0x5F20FC00) == 0x1E200000) {  // conversions between FP and integer
        bool sf = w >> 31;
        int rmode = (w >> 19) & 3, opc = (w >> 16) & 7;
        if (type == 2) {
            if (sf && rmode == 1 && opc == 6) line(setR(true, rd, std::format("c->v[{}].d[1]", rn)));
            else if (sf && rmode == 1 && opc == 7) line(std::format("c->v[{}].d[1] = {};", rd, X(rn)));
            else return false;
            return true;
        }
        if (type == 3) return false;
        if (rmode == 0 && (opc == 6 || opc == 7)) {  // FMOV general <-> FP
            if (sf != dbl) return false;
            if (opc == 6) line(setR(sf, rd, std::format("c->v[{}].{}", rn, dbl ? "d[0]" : "s[0]")));
            else line(dbl ? std::format("setv64(c, {}, {});", rd, X(rn)) : std::format("setv32(c, {}, {});", rd, W(rn)));
            return true;
        }
        if (rmode == 0 && (opc == 2 || opc == 3)) {  // SCVTF / UCVTF
            std::string iv = opc == 2 ? std::format("({}){}", ST(sf), R(sf, rn)) : R(sf, rn);
            line(std::format("{}(c, {}, ({}){});", setT, rd, dbl ? "double" : "float", iv));
            return true;
        }
        if (opc <= 1 || opc == 4 || opc == 5) {  // FCVT{N,P,M,Z,A}{S,U}
            int rmd;
            if (opc >= 4) {
                if (rmode != 0) return false;
                rmd = 4;
            } else rmd = frint_mode[rmode];
            bool uns = opc & 1;
            std::string fn = std::format("f2{}{}", uns ? "u" : "s", sf ? 64 : 32);
            line(setR(sf, rd, std::format("({}){}({}, {})", UT(sf), fn, Vn(rn), rmd)));
            return true;
        }
        return false;
    }
    if ((w & 0x5F200000) == 0x1E000000) {  // conversions between FP and fixed point
        bool sf = w >> 31;
        int rmode = (w >> 19) & 3, opc = (w >> 16) & 7, scale = (w >> 10) & 0x3F, fbits = 64 - scale;
        if (type > 1 || (!sf && scale < 32)) return false;
        if (rmode == 0 && (opc == 2 || opc == 3)) {
            std::string iv = opc == 2 ? std::format("({}){}", ST(sf), R(sf, rn)) : R(sf, rn);
            line(std::format("{}(c, {}, ({})ldexp((double){}, -{}));", setT, rd, dbl ? "double" : "float", iv, fbits));
            return true;
        }
        if (rmode == 3 && (opc == 0 || opc == 1)) {
            std::string fn = std::format("f2{}{}", (opc & 1) ? "u" : "s", sf ? 64 : 32);
            line(setR(sf, rd, std::format("({}){}(ldexp((double){}, {}), 3)", UT(sf), fn, Vn(rn), fbits)));
            return true;
        }
        return false;
    }
    if ((w & 0xFF000000) == 0x1F000000) {  // FMADD / FMSUB / FNMADD / FNMSUB
        if (type > 1) return false;
        int o1 = (w >> 21) & 1, o0 = (w >> 15) & 1, ra = (w >> 10) & 31;
        const char* fma = dbl ? "fma" : "fmaf";
        std::string n = Vn(rn), m = Vn(rm), a = Vn(ra), e;
        if (!o1 && !o0) e = std::format("{}({}, {}, {})", fma, n, m, a);
        else if (!o1) e = std::format("{}(-{}, {}, {})", fma, n, m, a);
        else if (!o0) e = std::format("{}(-{}, {}, -{})", fma, n, m, a);
        else e = std::format("{}({}, {}, -{})", fma, n, m, a);
        line(std::format("{}(c, {}, {});", setT, rd, e));
        return true;
    }
    if ((w & 0xFF200000) != 0x1E200000) return false;

    if ((w & 0xFF207C00) == 0x1E204000) {  // 1 source
        int opcode = (w >> 15) & 0x3F;
        if (opcode == 4 || opcode == 5) {  // FCVT between single and double
            if (opcode == 4 && type == 1) { line(std::format("setf(c, {}, (float)c->v[{}].fd[0]);", rd, rn)); return true; }
            if (opcode == 5 && type == 0) { line(std::format("setd(c, {}, (double)c->v[{}].f[0]);", rd, rn)); return true; }
            return false;
        }
        if (type > 1) return false;
        const char* bits = dbl ? "d[0]" : "s[0]";
        const char* setb = dbl ? "setv64" : "setv32";
        std::string sign = dbl ? "0x8000000000000000ull" : "0x80000000u";
        switch (opcode) {
        case 0: line(std::format("{}(c, {}, c->v[{}].{});", setb, rd, rn, bits)); return true;
        case 1: line(std::format("{}(c, {}, c->v[{}].{} & ~{});", setb, rd, rn, bits, sign)); return true;
        case 2: line(std::format("{}(c, {}, c->v[{}].{} ^ {});", setb, rd, rn, bits, sign)); return true;
        case 3: line(std::format("{}(c, {}, {}({}));", setT, rd, dbl ? "sqrt" : "sqrtf", Vn(rn))); return true;
        case 8: case 9: case 10: case 11: case 12: case 14: case 15: {
            static const int map[8] = {0, 1, 2, 3, 4, 0, 0, 0};
            line(std::format("{}(c, {}, b3_round_{}({}, {}));", setT, rd, sfx, Vn(rn), map[opcode - 8]));
            return true;
        }
        }
        return false;
    }
    if (type > 1) return false;
    if ((w & 0xFF200C00) == 0x1E200800) {  // 2 source
        std::string n = Vn(rn), m = Vn(rm), e;
        switch ((w >> 12) & 15) {
        case 0: e = std::format("{} * {}", n, m); break;
        case 1: e = std::format("{} / {}", n, m); break;
        case 2: e = std::format("{} + {}", n, m); break;
        case 3: e = std::format("{} - {}", n, m); break;
        case 4: e = std::format("fmax_{}({}, {})", sfx, n, m); break;
        case 5: e = std::format("fmin_{}({}, {})", sfx, n, m); break;
        case 6: e = std::format("fmaxnm_{}({}, {})", sfx, n, m); break;
        case 7: e = std::format("fminnm_{}({}, {})", sfx, n, m); break;
        case 8: e = std::format("-({} * {})", n, m); break;
        default: return false;
        }
        line(std::format("{}(c, {}, {});", setT, rd, e));
        return true;
    }
    if ((w & 0xFF203C07) == 0x1E202000) {  // FCMP / FCMPE
        bool zero = (w >> 3) & 1;
        line(std::format("fcmp_{}(c, {}, {});", sfx, Vn(rn), zero ? "0.0" : Vn(rm)));
        return true;
    }
    if ((w & 0xFF200C00) == 0x1E200400) {  // FCCMP / FCCMPE
        line(std::format("if (b3_cond(c, {})) fcmp_{}(c, {}, {}); else setnzcv(c, {});", (w >> 12) & 15, sfx, Vn(rn), Vn(rm), w & 15));
        return true;
    }
    if ((w & 0xFF200C00) == 0x1E200C00) {  // FCSEL
        const char* bits = dbl ? "d[0]" : "s[0]";
        line(std::format("{}(c, {}, b3_cond(c, {}) ? c->v[{}].{} : c->v[{}].{});", dbl ? "setv64" : "setv32", rd,
                         (w >> 12) & 15, rn, bits, rm, bits));
        return true;
    }
    if ((w & 0xFF201FE0) == 0x1E201000) {  // FMOV (immediate)
        uint32_t imm8 = (w >> 13) & 0xFF, b6 = (imm8 >> 6) & 1, sign = imm8 >> 7, frac = imm8 & 0xF, b54 = (imm8 >> 4) & 3;
        if (dbl) {
            uint64_t e = ((uint64_t)(b6 ^ 1) << 10) | (b6 ? 0x3FCull : 0) | b54;
            line(std::format("setv64(c, {}, {});", rd, hex(((uint64_t)sign << 63) | (e << 52) | ((uint64_t)frac << 48))));
        } else {
            uint32_t e = ((b6 ^ 1) << 7) | (b6 ? 0x7Cu : 0) | b54;
            line(std::format("setv32(c, {}, {});", rd, hex32((sign << 31) | (e << 23) | (frac << 19))));
        }
        return true;
    }
    return false;
}

}  // namespace b3
