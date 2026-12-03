// Advanced SIMD (NEON) -> C. Vector operations are emitted as small per-lane
// loops over the V128 union, which the C compiler re-vectorises for the host.
#include <bit>
#include <format>
#include <string>

#include "emit.hpp"
#include "emit_util.hpp"

namespace b3 {
using namespace util;
namespace {

struct LT {
    const char *u, *s, *f, *ut, *st, *ft;
    int bits;
};
LT lt(int size) {
    switch (size) {
    case 0: return {"b", "sb", "?", "uint8_t", "int8_t", "?", 8};
    case 1: return {"h", "sh", "?", "uint16_t", "int16_t", "?", 16};
    case 2: return {"s", "sw", "f", "uint32_t", "int32_t", "float", 32};
    default: return {"d", "sd", "fd", "uint64_t", "int64_t", "double", 64};
    }
}

void replace_all(std::string& s, const std::string& from, const std::string& to) {
    for (size_t p = s.find(from); p != std::string::npos; p = s.find(from, p + to.size())) s.replace(p, from.size(), to);
}

// Placeholders: @a @b @d (unsigned lanes of va/vb/vd), @sa.. (signed), @fa.. (float),
// @e @se @fe (element ve[0]), @U @S @F (lane types), @N (lane bits), @sfx (f/d).
std::string expand(std::string e, const LT& t) {
    const char* regs[4][3] = {{"a", "va", "[i]"}, {"b", "vb", "[i]"}, {"d", "vd", "[i]"}, {"e", "ve", "[0]"}};
    for (auto& r : regs) {
        replace_all(e, std::string("@s") + r[0], std::format("{}.{}{}", r[1], t.s, r[2]));
        replace_all(e, std::string("@f") + r[0], std::format("{}.{}{}", r[1], t.f, r[2]));
    }
    replace_all(e, "@sfx", t.bits == 64 ? "d" : "f");
    for (auto& r : regs) replace_all(e, std::string("@") + r[0], std::format("{}.{}{}", r[1], t.u, r[2]));
    replace_all(e, "@U", t.ut);
    replace_all(e, "@S", t.st);
    replace_all(e, "@F", t.ft);
    replace_all(e, "@N", std::to_string(t.bits));
    return e;
}

const char* lane(const LT& t, char kind) { return kind == 'f' ? t.f : kind == 's' ? t.s : t.u; }
const char* ltype(const LT& t, char kind) { return kind == 'f' ? t.ft : kind == 's' ? t.st : t.ut; }

std::string mask_of(const std::string& cond) { return std::format("(@U)-(int)({})", cond); }

uint64_t rep(uint64_t v, int bits) {
    uint64_t r = 0;
    for (int i = 0; i < 64; i += bits) r |= (v & ones(bits)) << i;
    return r;
}

uint64_t fp_expand(uint32_t imm8, bool dbl) {
    uint32_t b6 = (imm8 >> 6) & 1, sign = imm8 >> 7, frac = imm8 & 0xF, b54 = (imm8 >> 4) & 3;
    if (dbl) {
        uint64_t e = ((uint64_t)(b6 ^ 1) << 10) | (b6 ? 0x3FCull : 0) | b54;
        return ((uint64_t)sign << 63) | (e << 52) | ((uint64_t)frac << 48);
    }
    uint32_t e = ((b6 ^ 1) << 7) | (b6 ? 0x7Cu : 0) | b54;
    return (sign << 31) | (e << 23) | (frac << 19);
}

}  // namespace

// --------------------------------------------------------------------------------------------
namespace {
struct Simd {
    Emitter& em;
    uint32_t w;
    int rd, rn, rm, size;
    bool Q, U, scalar;

    void line(const std::string& s) { em.out += "    " + s + "\n"; }

    // r.<lane>[i] = expr for i in [0, n); r starts zeroed (upper lanes cleared).
    void vec(const LT& t, int n, char kind, const std::string& expr, const std::string& pre = "", int m = -1) {
        line(std::format("{{ V128 va = c->v[{}], vb = c->v[{}], vd = c->v[{}], ve = {{0}}, r = {{0}}; {} "
                         "for (int i = 0; i < {}; i++) r.{}[i] = ({})({}); c->v[{}] = r; }}",
                         rn, m < 0 ? rm : m, rd, expand(pre, t), n, lane(t, kind), ltype(t, kind), expand(expr, t), rd));
    }
    // Pairwise over the concatenation va:vb.
    void pair(const LT& t, int n, char kind, const std::string& expr) {
        const char* L = lane(t, kind);
        const char* T = ltype(t, kind);
        line(std::format("{{ V128 va = c->v[{0}], vb = c->v[{1}], r = {{0}}; for (int i = 0; i < {2}; i++) {{ int j = 2 * i; "
                         "{3} x = j < {2} ? va.{4}[j] : vb.{4}[j - {2}]; {3} y = j + 1 < {2} ? va.{4}[j + 1] : vb.{4}[j + 1 - {2}]; "
                         "r.{4}[i] = ({3})({5}); }} c->v[{6}] = r; }}",
                         rn, rm, n, T, L, expand(expr, t), rd));
    }
    int lanes(int bits) const { return scalar ? 1 : (Q ? 128 : 64) / bits; }

    bool three_same();
    bool misc();
    bool across();
    bool scalar_pair();
    bool three_diff();
    bool copy();
    bool permute();
    bool modimm();
    bool shift_imm();
    bool by_elem();
};

bool Simd::three_same() {
    int opcode = (w >> 11) & 31;
    if (opcode >= 0x18) {  // floating point
        int sz = size & 1, a = size >> 1;
        if (!scalar && sz && !Q) return false;
        LT t = lt(sz ? 3 : 2);
        int n = lanes(t.bits);
        int key = (U << 1) | a;
        std::string e;
        bool is_pair = false;
        switch (opcode) {
        case 0x18:
            if (key == 0) e = "fmaxnm_@sfx(@fa, @fb)";
            else if (key == 1) e = "fminnm_@sfx(@fa, @fb)";
            else { is_pair = true; e = key == 2 ? "fmaxnm_@sfx(x, y)" : "fminnm_@sfx(x, y)"; }
            break;
        case 0x19:
            if (key == 0) e = "fma@ffn(@fa, @fb, @fd)";
            else if (key == 1) e = "fma@ffn(-@fa, @fb, @fd)";
            else return false;
            break;
        case 0x1A:
            if (key == 0) e = "@fa + @fb";
            else if (key == 1) e = "@fa - @fb";
            else if (key == 2) { is_pair = true; e = "x + y"; }
            else e = "fabs@ffn(@fa - @fb)";
            break;
        case 0x1B:
            if (key == 0) e = "b3_fmulx_@sfx(@fa, @fb)";
            else if (key == 2) e = "@fa * @fb";
            else return false;
            break;
        case 0x1C:
            if (key == 0) { vec(t, n, 'u', mask_of("@fa == @fb")); return true; }
            if (key == 2) { vec(t, n, 'u', mask_of("@fa >= @fb")); return true; }
            if (key == 3) { vec(t, n, 'u', mask_of("@fa > @fb")); return true; }
            return false;
        case 0x1D:
            if (key == 2) { vec(t, n, 'u', mask_of("fabs@ffn(@fa) >= fabs@ffn(@fb)")); return true; }
            if (key == 3) { vec(t, n, 'u', mask_of("fabs@ffn(@fa) > fabs@ffn(@fb)")); return true; }
            return false;
        case 0x1E:
            if (key == 0) e = "fmax_@sfx(@fa, @fb)";
            else if (key == 1) e = "fmin_@sfx(@fa, @fb)";
            else { is_pair = true; e = key == 2 ? "fmax_@sfx(x, y)" : "fmin_@sfx(x, y)"; }
            break;
        case 0x1F:
            if (key == 0) e = "b3_frecps_@sfx(@fa, @fb)";
            else if (key == 1) e = "b3_frsqrts_@sfx(@fa, @fb)";
            else if (key == 2) e = "@fa / @fb";
            else return false;
            break;
        default: return false;
        }
        replace_all(e, "@ffn", sz ? "" : "f");
        if (is_pair) {
            if (scalar) return false;
            pair(t, n, 'f', e);
        } else vec(t, n, 'f', e);
        return true;
    }

    LT t = lt(size);
    int n = lanes(t.bits);
    if (!scalar && size == 3 && !Q) return false;
    switch (opcode) {
    case 0x01:
        vec(t, n, 'u', U ? "b3_sat_u((__int128)@a + @b, @N)" : "b3_sat_s((__int128)@sa + @sb, @N)");
        return true;
    case 0x05:
        vec(t, n, 'u', U ? "b3_sat_u((__int128)@a - (__int128)@b, @N)" : "b3_sat_s((__int128)@sa - @sb, @N)");
        return true;
    case 0x03: {
        if (scalar) return false;
        static const char* ops[2][4] = {{"@a & @b", "@a & ~@b", "@a | @b", "@a | ~@b"},
                                        {"@a ^ @b", "(@d & @a) | (~@d & @b)", "(@a & @b) | (@d & ~@b)", "(@d & @b) | (@a & ~@b)"}};
        vec(lt(3), Q ? 2 : 1, 'u', ops[U][size]);
        return true;
    }
    case 0x06: vec(t, n, 'u', mask_of(U ? "@a > @b" : "@sa > @sb")); return true;
    case 0x07: vec(t, n, 'u', mask_of(U ? "@a >= @b" : "@sa >= @sb")); return true;
    case 0x08: vec(t, n, 'u', U ? "b3_ushl(@a, (int8_t)@b, @N)" : "b3_sshl(@sa, (int8_t)@b, @N)"); return true;
    case 0x09: vec(t, n, 'u', U ? "b3_uqshl(@a, (int8_t)@b, @N)" : "b3_sqshl(@sa, (int8_t)@b, @N)"); return true;
    case 0x0A: vec(t, n, 'u', U ? "b3_urshl(@a, (int8_t)@b, @N)" : "b3_srshl(@sa, (int8_t)@b, @N)"); return true;
    case 0x0C: if (scalar) return false; vec(t, n, 'u', U ? "@a > @b ? @a : @b" : "@sa > @sb ? @sa : @sb"); return true;
    case 0x0D: if (scalar) return false; vec(t, n, 'u', U ? "@a < @b ? @a : @b" : "@sa < @sb ? @sa : @sb"); return true;
    case 0x0E:
        if (scalar) return false;
        vec(t, n, 'u', U ? "@a > @b ? @a - @b : @b - @a" : "@sa > @sb ? (@U)(@sa - @sb) : (@U)(@sb - @sa)");
        return true;
    case 0x0F:
        if (scalar) return false;
        vec(t, n, 'u', U ? "@d + (@a > @b ? @a - @b : @b - @a)" : "@d + (@sa > @sb ? (@U)(@sa - @sb) : (@U)(@sb - @sa))");
        return true;
    case 0x10: vec(t, n, 'u', U ? "@a - @b" : "@a + @b"); return true;
    case 0x11: vec(t, n, 'u', mask_of(U ? "@a == @b" : "(@a & @b) != 0")); return true;
    case 0x12: if (scalar) return false; vec(t, n, 'u', U ? "@d - (uint64_t)@a * @b" : "@d + (uint64_t)@a * @b"); return true;
    case 0x13: if (scalar || U) return false; vec(t, n, 'u', "(uint64_t)@a * @b"); return true;
    case 0x14: if (scalar) return false; pair(t, n, U ? 'u' : 's', "x > y ? x : y"); return true;
    case 0x15: if (scalar) return false; pair(t, n, U ? 'u' : 's', "x < y ? x : y"); return true;
    case 0x16:
        if (size != 1 && size != 2) return false;
        vec(t, n, 'u', U ? "b3_sat_s(((__int128)@sa * @sb * 2 + ((__int128)1 << (@N - 1))) >> @N, @N)"
                         : "b3_sat_s(((__int128)@sa * @sb * 2) >> @N, @N)");
        return true;
    case 0x17: if (scalar || U) return false; pair(t, n, 'u', "x + y"); return true;
    }
    return false;
}

bool Simd::misc() {
    int opcode = (w >> 12) & 31;
    // floating-point forms
    bool fp = opcode >= 0x16 || ((size >> 1) && opcode >= 0x0C && opcode <= 0x0F);
    if (fp) {
        int sz = size & 1, a = size >> 1;
        LT t = lt(sz ? 3 : 2);
        int n = lanes(t.bits);
        if (!scalar && sz && !Q && opcode != 0x16 && opcode != 0x17) return false;
        const char* ffn = sz ? "" : "f";
        auto F = [&](std::string e) { replace_all(e, "@ffn", ffn); return e; };
        if (opcode == 0x16 && !a && !U && !scalar) {  // FCVTN/FCVTN2 (double -> single)
            if (!sz) return false;
            line(std::format("{{ V128 va = c->v[{}], r = {}; for (int i = 0; i < 2; i++) r.f[{} + i] = (float)va.fd[i]; c->v[{}] = r; }}",
                             rn, Q ? std::format("c->v[{}]", rd) : "(V128){0}", Q ? 2 : 0, rd));
            return true;
        }
        if (opcode == 0x17 && !a && !U && !scalar) {  // FCVTL/FCVTL2 (single -> double)
            if (!sz) return false;
            line(std::format("{{ V128 va = c->v[{}], r = {{0}}; for (int i = 0; i < 2; i++) r.fd[i] = (double)va.f[{} + i]; c->v[{}] = r; }}",
                             rn, Q ? 2 : 0, rd));
            return true;
        }
        static const int frint[2][2][2] = {{{0, 2}, {1, 3}}, {{4, 0}, {-1, 0}}};  // [U][a][opcode&1]
        static const int cvt_rm[2][2] = {{0, 2}, {1, 3}};                          // [a][opcode&1]
        switch (opcode) {
        case 0x0C: vec(t, n, 'u', mask_of(U ? "@fa >= 0" : "@fa > 0")); return true;
        case 0x0D: vec(t, n, 'u', mask_of(U ? "@fa <= 0" : "@fa == 0")); return true;
        case 0x0E: if (U) return false; vec(t, n, 'u', mask_of("@fa < 0")); return true;
        case 0x0F:
            vec(t, n, 'u', U ? (sz ? "@a ^ 0x8000000000000000ull" : "@a ^ 0x80000000u")
                             : (sz ? "@a & ~0x8000000000000000ull" : "@a & ~0x80000000u"));
            return true;
        case 0x18:
        case 0x19: {
            int rm_ = frint[U][a][opcode & 1];
            if (rm_ < 0) return false;
            vec(t, n, 'f', std::format("b3_round_@sfx(@fa, {})", rm_));
            return true;
        }
        case 0x1A:
        case 0x1B:
        case 0x1C: {
            int rm_ = opcode == 0x1C ? (a ? -1 : 4) : cvt_rm[a][opcode & 1];
            if (rm_ < 0) return false;
            vec(t, n, 'u', std::format("f2{}{}(@fa, {})", U ? "u" : "s", t.bits, rm_));
            return true;
        }
        case 0x1D:
            if (!a) vec(t, n, 'f', U ? "(@F)@a" : "(@F)@sa");
            else vec(t, n, 'f', U ? "b3_frsqrte_@sfx(@fa)" : "b3_frecpe_@sfx(@fa)");
            return true;
        case 0x1F:
            if (!(U && a)) return false;
            vec(t, n, 'f', F("sqrt@ffn(@fa)"));
            return true;
        }
        return false;
    }

    LT t = lt(size);
    int n = lanes(t.bits);
    if (!scalar && size == 3 && !Q && opcode != 0x12 && opcode != 0x14) return false;
    switch (opcode) {
    case 0x00:
    case 0x01: {  // REV64 / REV32 / REV16
        if (scalar) return false;
        int group = opcode == 1 ? 2 : (U ? 4 : 8);
        if ((opcode == 1 && U) || (1 << size) >= group) return false;
        int x = group / (1 << size) - 1;
        line(std::format("{{ V128 va = c->v[{}], r = {{0}}; for (int i = 0; i < {}; i++) r.{}[i] = va.{}[i ^ {}]; c->v[{}] = r; }}",
                         rn, n, t.u, t.u, x, rd));
        return true;
    }
    case 0x02:
    case 0x06: {  // SADDLP/UADDLP, SADALP/UADALP
        if (scalar || size == 3) return false;
        LT wt = lt(size + 1);
        int nw = (Q ? 128 : 64) / wt.bits;
        const char* L = U ? t.u : t.s;
        line(std::format("{{ V128 va = c->v[{}], vd = c->v[{}], r = {{0}}; for (int i = 0; i < {}; i++) r.{}[i] = ({})({}(int64_t)va.{}[2 * i] + (int64_t)va.{}[2 * i + 1]); c->v[{}] = r; }}",
                         rn, rd, nw, wt.u, wt.ut, opcode == 6 ? std::format("vd.{}[i] + ", wt.u) : "", L, L, rd));
        return true;
    }
    case 0x04:
        if (scalar) return false;
        if (U) vec(t, n, 'u', std::format("clz64((uint64_t)@a) - {}", 64 - t.bits));
        else vec(t, n, 'u', std::format("cls64((uint64_t)(int64_t)@sa) - {}", 64 - t.bits));
        return true;
    case 0x05:
        if (scalar) return false;
        if (!U && size == 0) vec(t, n, 'u', "__builtin_popcount(@a)");
        else if (U && size == 0) vec(t, n, 'u', "~@a");
        else if (U && size == 1) vec(lt(0), Q ? 16 : 8, 'u', "rbit64(@a) >> 56");
        else return false;
        return true;
    case 0x08: vec(t, n, 'u', mask_of(U ? "@sa >= 0" : "@sa > 0")); return true;
    case 0x09: vec(t, n, 'u', mask_of(U ? "@sa <= 0" : "@a == 0")); return true;
    case 0x0A: if (U) return false; vec(t, n, 'u', mask_of("@sa < 0")); return true;
    case 0x0B: vec(t, n, 'u', U ? "(@U)0 - @a" : "@sa < 0 ? (@U)0 - @a : @a"); return true;
    case 0x12:
    case 0x14: {  // XTN / SQXTUN / SQXTN / UQXTN (narrow from 2*size)
        if (size == 3) return false;
        LT wt = lt(size + 1);
        int nn = scalar ? 1 : 64 / t.bits, off = (!scalar && Q) ? nn : 0;
        std::string v;
        if (opcode == 0x12 && !U) v = std::format("va.{}[i]", wt.u);
        else if (opcode == 0x12) v = std::format("b3_sat_u((__int128)va.{}[i], {})", wt.s, t.bits);
        else if (!U) v = std::format("b3_sat_s((__int128)va.{}[i], {})", wt.s, t.bits);
        else v = std::format("b3_sat_u((__int128)va.{}[i], {})", wt.u, t.bits);
        if (scalar && opcode == 0x12 && !U) return false;
        line(std::format("{{ V128 va = c->v[{}], r = {}; for (int i = 0; i < {}; i++) r.{}[{} + i] = ({})({}); c->v[{}] = r; }}",
                         rn, off ? std::format("c->v[{}]", rd) : "(V128){0}", nn, t.u, off, t.ut, v, rd));
        return true;
    }
    }
    return false;
}

bool Simd::across() {
    int opcode = (w >> 12) & 31;
    LT t = lt(size);
    int n = (Q ? 128 : 64) / t.bits;
    if (opcode == 0x0C || opcode == 0x0F) {  // FMAXNMV / FMINNMV / FMAXV / FMINV (single)
        if (!U || (size & 1) || !Q) return false;
        bool mn = size >> 1;
        const char* fn = opcode == 0x0C ? (mn ? "fminnm_f" : "fmaxnm_f") : (mn ? "fmin_f" : "fmax_f");
        line(std::format("{{ V128 va = c->v[{0}]; float m = {1}({1}(va.f[0], va.f[1]), {1}(va.f[2], va.f[3])); setf(c, {2}, m); }}", rn, fn, rd));
        return true;
    }
    if (size == 3 || (size == 2 && !Q)) return false;
    const char* L = U ? t.u : t.s;
    const char* T = U ? t.ut : t.st;
    switch (opcode) {
    case 0x1B:
        if (U) return false;
        line(std::format("{{ V128 va = c->v[{}], r = {{0}}; {} s = 0; for (int i = 0; i < {}; i++) s += va.{}[i]; r.{}[0] = s; c->v[{}] = r; }}",
                         rn, t.ut, n, t.u, t.u, rd));
        return true;
    case 0x0A:
    case 0x1A:
        line(std::format("{{ V128 va = c->v[{}], r = {{0}}; {} s = va.{}[0]; for (int i = 1; i < {}; i++) if (va.{}[i] {} s) s = va.{}[i]; r.{}[0] = ({})s; c->v[{}] = r; }}",
                         rn, T, L, n, L, opcode == 0x0A ? ">" : "<", L, t.u, t.ut, rd));
        return true;
    case 0x03: {
        LT wt = lt(size + 1);
        line(std::format("{{ V128 va = c->v[{}], r = {{0}}; int64_t s = 0; for (int i = 0; i < {}; i++) s += (int64_t)va.{}[i]; r.{}[0] = ({})s; c->v[{}] = r; }}",
                         rn, n, L, wt.u, wt.ut, rd));
        return true;
    }
    }
    return false;
}

bool Simd::scalar_pair() {
    int opcode = (w >> 12) & 31;
    if (opcode == 0x1B && !U && size == 3) {
        line(std::format("setv64(c, {}, c->v[{}].d[0] + c->v[{}].d[1]);", rd, rn, rn));
        return true;
    }
    if (!U) return false;
    int sz = size & 1, a = size >> 1;
    const char* L = sz ? "fd" : "f";
    const char* sfx = sz ? "d" : "f";
    std::string e;
    switch (opcode) {
    case 0x0C: e = std::format("{}_{}", a ? "fminnm" : "fmaxnm", sfx); break;
    case 0x0D: if (a) return false; e = "+"; break;
    case 0x0F: e = std::format("{}_{}", a ? "fmin" : "fmax", sfx); break;
    default: return false;
    }
    std::string v = e == "+" ? std::format("c->v[{0}].{1}[0] + c->v[{0}].{1}[1]", rn, L)
                             : std::format("{0}(c->v[{1}].{2}[0], c->v[{1}].{2}[1])", e, rn, L);
    line(std::format("set{}(c, {}, {});", sfx, rd, v));
    return true;
}

bool Simd::three_diff() {
    int opcode = (w >> 12) & 15;
    if (size == 3) return false;
    LT nt = lt(size), wt = lt(size + 1);
    int nres = 64 / nt.bits, off = Q ? nres : 0;
    const char* NL = U ? nt.u : nt.s;
    auto ex = [&](const char* v) { return std::format("(int64_t){}.{}[i + {}]", v, NL, off); };
    std::string e;
    switch (opcode) {
    case 0x0: e = ex("va") + " + " + ex("vb"); break;
    case 0x1: e = std::format("(int64_t)va.{}[i] + {}", U ? wt.u : wt.s, ex("vb")); break;
    case 0x2: e = ex("va") + " - " + ex("vb"); break;
    case 0x3: e = std::format("(int64_t)va.{}[i] - {}", U ? wt.u : wt.s, ex("vb")); break;
    case 0x5: e = std::format("vd.{2}[i] + ({0} > {1} ? {0} - {1} : {1} - {0})", ex("va"), ex("vb"), wt.u); break;
    case 0x7: e = std::format("({0} > {1} ? {0} - {1} : {1} - {0})", ex("va"), ex("vb")); break;
    case 0x8: e = std::format("vd.{}[i] + (uint64_t)({} * {})", wt.u, ex("va"), ex("vb")); break;
    case 0xA: e = std::format("vd.{}[i] - (uint64_t)({} * {})", wt.u, ex("va"), ex("vb")); break;
    case 0xC: e = ex("va") + " * " + ex("vb"); break;
    default: return false;
    }
    line(std::format("{{ V128 va = c->v[{}], vb = c->v[{}], vd = c->v[{}], r = {{0}}; for (int i = 0; i < {}; i++) r.{}[i] = ({})({}); c->v[{}] = r; }}",
                     rn, rm, rd, nres, wt.u, wt.ut, e, rd));
    return true;
}

bool Simd::copy() {
    int imm5 = (w >> 16) & 31, imm4 = (w >> 11) & 15, op = (w >> 29) & 1;
    if (!(imm5 & 0xF)) return false;
    int sz = std::countr_zero((unsigned)imm5), idx = imm5 >> (sz + 1);
    LT t = lt(sz);
    if (scalar) {  // DUP (element), scalar form
        line(std::format("{{ V128 r = {{0}}; r.{0}[0] = c->v[{1}].{0}[{2}]; c->v[{3}] = r; }}", t.u, rn, idx, rd));
        return true;
    }
    int n = (Q ? 128 : 64) / t.bits;
    if (op) {  // INS (element)
        if (!Q) return false;
        int si = imm4 >> sz;
        line(std::format("{{ {} v = c->v[{}].{}[{}]; c->v[{}].{}[{}] = v; }}", t.ut, rn, t.u, si, rd, t.u, idx));
        return true;
    }
    switch (imm4) {
    case 0:
        if (sz == 3 && !Q) return false;
        line(std::format("{{ {} v = c->v[{}].{}[{}]; V128 r = {{0}}; for (int i = 0; i < {}; i++) r.{}[i] = v; c->v[{}] = r; }}",
                         t.ut, rn, t.u, idx, n, t.u, rd));
        return true;
    case 1:
        if (sz == 3 && !Q) return false;
        line(std::format("{{ {} v = ({}){}; V128 r = {{0}}; for (int i = 0; i < {}; i++) r.{}[i] = v; c->v[{}] = r; }}",
                         t.ut, t.ut, X(rn), n, t.u, rd));
        return true;
    case 3:
        if (!Q) return false;
        line(std::format("c->v[{}].{}[{}] = ({}){};", rd, t.u, idx, t.ut, X(rn)));
        return true;
    case 5:
        if (sz >= (Q ? 3 : 2)) return false;
        line(setR(Q, rd, std::format("({})({})c->v[{}].{}[{}]", Q ? "uint64_t" : "uint32_t", Q ? "int64_t" : "int32_t", rn, t.s, idx)));
        return true;
    case 7:
        if ((sz == 3) != Q) return false;
        line(setR(Q, rd, std::format("c->v[{}].{}[{}]", rn, t.u, idx)));
        return true;
    }
    return false;
}

bool Simd::permute() {
    int opcode = (w >> 12) & 7;
    LT t = lt(size);
    if (size == 3 && !Q) return false;
    int n = (Q ? 128 : 64) / t.bits;
    std::string e;
    switch (opcode) {
    case 1: e = std::format("i < {0} ? va.@L[2 * i] : vb.@L[2 * i - {1}]", n / 2, n); break;
    case 5: e = std::format("i < {0} ? va.@L[2 * i + 1] : vb.@L[2 * i + 1 - {1}]", n / 2, n); break;
    case 2: e = "(i & 1) ? vb.@L[i - 1] : va.@L[i]"; break;
    case 6: e = "(i & 1) ? vb.@L[i] : va.@L[i + 1]"; break;
    case 3: e = "(i & 1) ? vb.@L[i / 2] : va.@L[i / 2]"; break;
    case 7: e = std::format("(i & 1) ? vb.@L[{0} + i / 2] : va.@L[{0} + i / 2]", n / 2); break;
    default: return false;
    }
    replace_all(e, "@L", t.u);
    line(std::format("{{ V128 va = c->v[{}], vb = c->v[{}], r = {{0}}; for (int i = 0; i < {}; i++) r.{}[i] = {}; c->v[{}] = r; }}",
                     rn, rm, n, t.u, e, rd));
    return true;
}

bool Simd::modimm() {
    int op = (w >> 29) & 1, cmode = (w >> 12) & 15;
    uint32_t imm8 = (((w >> 16) & 7) << 5) | ((w >> 5) & 31);
    uint64_t imm;
    switch (cmode >> 1) {
    case 0: imm = rep(imm8, 32); break;
    case 1: imm = rep((uint64_t)imm8 << 8, 32); break;
    case 2: imm = rep((uint64_t)imm8 << 16, 32); break;
    case 3: imm = rep((uint64_t)imm8 << 24, 32); break;
    case 4: imm = rep(imm8, 16); break;
    case 5: imm = rep((uint64_t)imm8 << 8, 16); break;
    case 6: imm = rep((cmode & 1) ? (((uint64_t)imm8 << 16) | 0xFFFF) : (((uint64_t)imm8 << 8) | 0xFF), 32); break;
    default:
        if (!(cmode & 1) && !op) imm = rep(imm8, 8);
        else if (!(cmode & 1)) {
            imm = 0;
            for (int i = 0; i < 8; i++) if (imm8 & (1u << i)) imm |= 0xFFull << (8 * i);
        } else if (!op) imm = rep(fp_expand(imm8, false), 32);
        else {
            if (!Q) return false;
            imm = fp_expand(imm8, true);
        }
    }
    bool orr_bic = (cmode & 1) && cmode < 12;
    std::string hi = Q ? "" : std::format(" c->v[{}].d[1] = 0;", rd);
    if (orr_bic) {
        if (!op) line(std::format("c->v[{0}].d[0] |= {1};{2}", rd, hex(imm), Q ? std::format(" c->v[{}].d[1] |= {};", rd, hex(imm)) : hi));
        else line(std::format("c->v[{0}].d[0] &= {1};{2}", rd, hex(~imm), Q ? std::format(" c->v[{}].d[1] &= {};", rd, hex(~imm)) : hi));
        return true;
    }
    bool invert = op && cmode < 14;
    uint64_t v = invert ? ~imm : imm;
    line(std::format("{{ V128 r = {{0}}; r.d[0] = {}; r.d[1] = {}; c->v[{}] = r; }}", hex(v), Q ? hex(v) : "0", rd));
    return true;
}

bool Simd::shift_imm() {
    int immh = (w >> 19) & 15, immb = (w >> 16) & 7, opcode = (w >> 11) & 31;
    if (!immh) return false;
    int hsb = 31 - std::countl_zero((unsigned)immh);
    int esize = 8 << hsb, imm = (immh << 3) | immb;
    int rsh = 2 * esize - imm, lsh = imm - esize;
    LT t = lt(hsb);
    bool narrow = opcode >= 0x10 && opcode <= 0x13, wide = opcode == 0x14;
    if (!scalar && esize == 64 && !Q && !narrow && !wide) return false;
    int n = lanes(esize);

    switch (opcode) {
    case 0x00: case 0x02: case 0x04: case 0x06: {  // [SU]SHR, [SU]SRA, [SU]RSHR, [SU]RSRA
        std::string s;
        bool round = opcode & 4;
        if (round) s = U ? std::format("b3_rshr_u(@a, {})", rsh) : std::format("(@U)b3_rshr_s(@sa, {})", rsh);
        else if (U) s = rsh >= esize ? "0" : std::format("(@a >> {})", rsh);
        else s = std::format("(@U)(@sa >> {})", rsh >= esize ? esize - 1 : rsh);
        vec(t, n, 'u', (opcode & 2) ? "@d + " + s : s);
        return true;
    }
    case 0x0A:
        if (!U) vec(t, n, 'u', std::format("@a << {}", lsh));
        else vec(t, n, 'u', std::format("(@a << {}) | (@d & {})", lsh, hex(ones(lsh))));
        return true;
    case 0x08:
        if (!U) return false;
        if (rsh >= esize) vec(t, n, 'u', "@d");
        else vec(t, n, 'u', std::format("(@a >> {}) | (@d & {})", rsh, hex(~(ones(esize) >> rsh) & ones(esize))));
        return true;
    case 0x14: {  // SSHLL / USHLL
        if (scalar || esize == 64) return false;
        LT wt = lt(hsb + 1);
        int nres = 64 / esize, off = Q ? nres : 0;
        line(std::format("{{ V128 va = c->v[{}], r = {{0}}; for (int i = 0; i < {}; i++) r.{}[i] = ({})((uint64_t)(int64_t)va.{}[i + {}] << {}); c->v[{}] = r; }}",
                         rn, nres, wt.u, wt.ut, U ? t.u : t.s, off, lsh, rd));
        return true;
    }
    case 0x10: case 0x11: case 0x12: case 0x13: {  // SHRN, RSHRN, [SU]Q[R]SHRN, SQ[R]SHRUN
        if (esize == 64) return false;
        LT wt = lt(hsb + 1);
        int nn = scalar ? 1 : 64 / esize, off = (!scalar && Q) ? nn : 0;
        bool round = opcode & 1;
        std::string v;
        if (opcode <= 0x11 && !U) {
            if (scalar) return false;
            v = round ? std::format("b3_rshr_u(va.{}[i], {})", wt.u, rsh) : std::format("va.{}[i] >> {}", wt.u, rsh);
        } else if (opcode <= 0x11) {  // SQSHRUN / SQRSHRUN
            v = std::format("b3_sat_u((__int128)({}), {})", round ? std::format("b3_rshr_s(va.{}[i], {})", wt.s, rsh) : std::format("va.{}[i] >> {}", wt.s, rsh), esize);
        } else if (U) {
            v = std::format("b3_sat_u((__int128)({}), {})", round ? std::format("b3_rshr_u(va.{}[i], {})", wt.u, rsh) : std::format("va.{}[i] >> {}", wt.u, rsh), esize);
        } else {
            v = std::format("b3_sat_s((__int128)({}), {})", round ? std::format("b3_rshr_s(va.{}[i], {})", wt.s, rsh) : std::format("va.{}[i] >> {}", wt.s, rsh), esize);
        }
        line(std::format("{{ V128 va = c->v[{}], r = {}; for (int i = 0; i < {}; i++) r.{}[{} + i] = ({})({}); c->v[{}] = r; }}",
                         rn, off ? std::format("c->v[{}]", rd) : "(V128){0}", nn, t.u, off, t.ut, v, rd));
        return true;
    }
    case 0x1C:  // [SU]CVTF (fixed point)
        if (esize < 32) return false;
        vec(t, n, 'f', std::format("(@F)ldexp((double){}, -{})", U ? "@a" : "@sa", rsh));
        return true;
    case 0x1F:  // FCVTZ[SU] (fixed point)
        if (esize < 32) return false;
        vec(t, n, 'u', std::format("f2{}{}(ldexp((double)@fa, {}), 3)", U ? "u" : "s", esize, rsh));
        return true;
    }
    return false;
}

bool Simd::by_elem() {
    int opcode = (w >> 12) & 15, L = (w >> 21) & 1, M = (w >> 20) & 1, rm4 = (w >> 16) & 15, H = (w >> 11) & 1;
    if ((opcode == 1 || opcode == 5 || opcode == 9) && (size & 2)) {  // FMLA / FMLS / FMUL / FMULX
        int sz = size & 1;
        if (sz && L) return false;
        if (!scalar && sz && !Q) return false;
        int idx = sz ? H : ((H << 1) | L), rmf = (M << 4) | rm4;
        LT t = lt(sz ? 3 : 2);
        int n = lanes(t.bits);
        const char* fma = sz ? "fma" : "fmaf";
        std::string pre = std::format("ve.{0}[0] = c->v[{1}].{0}[{2}];", t.u, rmf, idx), e;
        if (opcode == 1) e = std::format("{}(@fa, @fe, @fd)", fma);
        else if (opcode == 5) e = std::format("{}(-@fa, @fe, @fd)", fma);
        else e = U ? "b3_fmulx_@sfx(@fa, @fe)" : "@fa * @fe";
        if (opcode != 9 && U) return false;
        vec(t, n, 'f', e, pre);
        return true;
    }
    int idx, rmi;
    if (size == 1) { idx = (H << 2) | (L << 1) | M; rmi = rm4; }
    else if (size == 2) { idx = (H << 1) | L; rmi = (M << 4) | rm4; }
    else return false;
    LT t = lt(size);
    int n = lanes(t.bits);
    std::string pre = std::format("ve.{0}[0] = c->v[{1}].{0}[{2}];", t.u, rmi, idx);
    if (!scalar) {
        if (opcode == 8 && !U) { vec(t, n, 'u', "(uint64_t)@a * @e", pre); return true; }
        if (opcode == 0 && U) { vec(t, n, 'u', "@d + (uint64_t)@a * @e", pre); return true; }
        if (opcode == 4 && U) { vec(t, n, 'u', "@d - (uint64_t)@a * @e", pre); return true; }
        if (opcode == 0xA || opcode == 0x2 || opcode == 0x6) {  // [SU]MULL, [SU]MLAL, [SU]MLSL by element
            LT wt = lt(size + 1);
            int nres = 64 / t.bits, off = Q ? nres : 0;
            const char* NL = U ? t.u : t.s;
            std::string prod = std::format("(uint64_t)((int64_t)va.{0}[i + {1}] * (int64_t)c->v[{2}].{0}[{3}])", NL, off, rmi, idx);
            std::string e = opcode == 0xA ? prod : std::format("vd.{}[i] {} {}", wt.u, opcode == 2 ? '+' : '-', prod);
            line(std::format("{{ V128 va = c->v[{}], vd = c->v[{}], r = {{0}}; for (int i = 0; i < {}; i++) r.{}[i] = ({})({}); c->v[{}] = r; }}",
                             rn, rd, nres, wt.u, wt.ut, e, rd));
            return true;
        }
    }
    if (opcode == 0xC || opcode == 0xD) {  // SQDMULH / SQRDMULH by element
        vec(t, n, 'u', opcode == 0xD ? "b3_sat_s(((__int128)@sa * @se * 2 + ((__int128)1 << (@N - 1))) >> @N, @N)"
                                     : "b3_sat_s(((__int128)@sa * @se * 2) >> @N, @N)", pre);
        return true;
    }
    return false;
}
}  // namespace

bool Emitter::emit_simd(uint32_t w, uint64_t pc) {
    (void)pc;
    Simd s{*this, w, (int)(w & 31), (int)((w >> 5) & 31), (int)((w >> 16) & 31), (int)((w >> 22) & 3),
           (bool)((w >> 30) & 1), (bool)((w >> 29) & 1), (bool)((w >> 28) & 1)};
    if ((w & 0x9F200400) == 0x0E200400 || (w & 0xDF200400) == 0x5E200400) return s.three_same();
    if ((w & 0x9F3E0C00) == 0x0E200800 || (w & 0xDF3E0C00) == 0x5E200800) return s.misc();
    if ((w & 0x9F3E0C00) == 0x0E300800) return s.across();
    if ((w & 0xDF3E0C00) == 0x5E300800) return s.scalar_pair();
    if ((w & 0x9F200C00) == 0x0E200000) return s.three_diff();
    if ((w & 0x9FE08400) == 0x0E000400 || (w & 0xFFE0FC00) == 0x5E000400) return s.copy();
    if ((w & 0xBF208C00) == 0x0E000800) return s.permute();
    if ((w & 0xBFE08400) == 0x2E000000) {  // EXT
        int imm4 = (w >> 11) & 15, nb = s.Q ? 16 : 8;
        if (!s.Q && imm4 >= 8) return false;
        s.line(std::format("{{ V128 va = c->v[{}], vb = c->v[{}], r = {{0}}; for (int i = 0; i < {}; i++) {{ int j = i + {}; r.b[i] = j < {} ? va.b[j] : vb.b[j - {}]; }} c->v[{}] = r; }}",
                           s.rn, s.rm, nb, imm4, nb, nb, s.rd));
        return true;
    }
    if ((w & 0xBFE08C00) == 0x0E000000) {  // TBL / TBX
        int len = (w >> 13) & 3, tbx = (w >> 12) & 1, nb = s.Q ? 16 : 8;
        std::string cp;
        for (int i = 0; i <= len; i++) cp += std::format(" memcpy(t + {}, &c->v[{}], 16);", 16 * i, (s.rn + i) % 32);
        s.line(std::format("{{ uint8_t t[64];{} V128 vi = c->v[{}], vd = c->v[{}], r = {{0}}; for (int i = 0; i < {}; i++) {{ unsigned k = vi.b[i]; "
                           "r.b[i] = k < {} ? t[k] : {}; }} c->v[{}] = r; }}",
                           cp, s.rm, s.rd, nb, 16 * (len + 1), tbx ? "vd.b[i]" : "0", s.rd));
        return true;
    }
    if ((w & 0x9F800400) == 0x0F000400) return ((w >> 19) & 15) ? s.shift_imm() : s.modimm();
    if ((w & 0xDF800400) == 0x5F000400) return s.shift_imm();
    if ((w & 0x9F000400) == 0x0F000000 || (w & 0xDF000400) == 0x5F000000) return s.by_elem();
    return false;
}

// ------------------------------------------------------------------ LD1/ST1/LD2.. structures
bool Emitter::emit_simd_ldst(uint32_t w, uint64_t pc) {
    (void)pc;
    int rt = w & 31, rn = (w >> 5) & 31, rm = (w >> 16) & 31;
    bool Q = (w >> 30) & 1, L = (w >> 22) & 1, post = (w >> 23) & 1;
    std::string base = XS(rn);
    auto writeback = [&](int total) {
        if (!post) return std::string();
        return rm == 31 ? std::format(" {} = a + {};", base, total) : std::format(" {} = a + {};", base, X(rm));
    };

    if ((w & 0xBFBF0000) == 0x0C000000 || (w & 0xBFA00000) == 0x0C800000) {  // multiple structures
        int opcode = (w >> 12) & 15, size = (w >> 10) & 3, rpt, selem;
        switch (opcode) {
        case 0x0: rpt = 1; selem = 4; break;
        case 0x2: rpt = 4; selem = 1; break;
        case 0x4: rpt = 1; selem = 3; break;
        case 0x6: rpt = 3; selem = 1; break;
        case 0x7: rpt = 1; selem = 1; break;
        case 0x8: rpt = 1; selem = 2; break;
        case 0xA: rpt = 2; selem = 1; break;
        default: return false;
        }
        if (size == 3 && !Q && selem > 1) return false;
        int eb = 1 << size, regb = Q ? 16 : 8, elems = regb / eb, total = rpt * selem * regb;
        LT t = lt(size);
        std::string body;
        if (selem == 1) {
            for (int r = 0; r < rpt; r++) {
                int reg = (rt + r) % 32;
                body += L ? std::format(" c->v[{}] = ldv(c, a + {}, {});", reg, r * regb, regb)
                          : std::format(" stv(c, a + {}, c->v[{}], {});", r * regb, reg, regb);
            }
        } else {
            if (L) {
                body += " V128";
                for (int s = 0; s < selem; s++) body += std::format("{} t{} = {{0}}", s ? "," : "", s);
                body += std::format("; for (int e = 0; e < {}; e++) {{", elems);
                for (int s = 0; s < selem; s++) body += std::format(" t{}.{}[e] = ld{}(c, a + (e * {} + {}) * {});", s, t.u, eb * 8, selem, s, eb);
                body += " }";
                for (int s = 0; s < selem; s++) body += std::format(" c->v[{}] = t{};", (rt + s) % 32, s);
            } else {
                body += std::format(" for (int e = 0; e < {}; e++) {{", elems);
                for (int s = 0; s < selem; s++) body += std::format(" st{}(c, a + (e * {} + {}) * {}, c->v[{}].{}[e]);", eb * 8, selem, s, eb, (rt + s) % 32, t.u);
                body += " }";
            }
        }
        line(std::format("{{ uint64_t a = {};{}{} }}", base, body, writeback(total)));
        return true;
    }

    if ((w & 0xBF9F0000) == 0x0D000000 || (w & 0xBF800000) == 0x0D800000) {  // single structure
        int R = (w >> 21) & 1, opcode = (w >> 13) & 7, S = (w >> 12) & 1, size = (w >> 10) & 3;
        int selem = (((opcode & 1) << 1) | R) + 1, scale = opcode >> 1, index = 0;
        bool replicate = scale == 3;
        if (replicate) {
            if (!L || S) return false;
            scale = size;
        } else if (scale == 0) {
            index = (Q << 3) | (S << 2) | size;
        } else if (scale == 1) {
            if (size & 1) return false;
            index = (Q << 2) | (S << 1) | (size >> 1);
        } else {
            if (size & 2) return false;
            if (size & 1) {
                if (S) return false;
                scale = 3;
                index = Q;
            } else index = (Q << 1) | S;
        }
        int eb = 1 << scale;
        LT t = lt(scale);
        std::string body;
        for (int s = 0; s < selem; s++) {
            int reg = (rt + s) % 32;
            if (replicate)
                body += std::format(" {{ {} v = ld{}(c, a + {}); V128 r = {{0}}; for (int i = 0; i < {}; i++) r.{}[i] = v; c->v[{}] = r; }}",
                                    t.ut, eb * 8, s * eb, (Q ? 16 : 8) / eb, t.u, reg);
            else if (L) body += std::format(" c->v[{}].{}[{}] = ld{}(c, a + {});", reg, t.u, index, eb * 8, s * eb);
            else body += std::format(" st{}(c, a + {}, c->v[{}].{}[{}]);", eb * 8, s * eb, reg, t.u, index);
        }
        line(std::format("{{ uint64_t a = {};{}{} }}", base, body, writeback(selem * eb)));
        return true;
    }
    return false;
}

}  // namespace b3
