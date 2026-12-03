#pragma once
// Small helpers shared by the emitter source files.
#include <cstdint>
#include <format>
#include <string>

namespace b3::util {

inline std::string hex(uint64_t v) { return std::format("0x{:X}ull", v); }
inline std::string hex32(uint32_t v) { return std::format("0x{:X}u", v); }
inline uint64_t ones(int n) { return n >= 64 ? ~0ull : ((1ull << n) - 1); }
inline int64_t sext(uint64_t v, int bits) {
    uint64_t m = 1ull << (bits - 1);
    v &= ones(bits);
    return (int64_t)((v ^ m) - m);
}

inline std::string X(int r) { return r == 31 ? std::string("0ull") : std::format("c->x[{}]", r); }
inline std::string XS(int r) { return r == 31 ? std::string("c->sp") : std::format("c->x[{}]", r); }
inline std::string W(int r) { return r == 31 ? std::string("0u") : std::format("((uint32_t)c->x[{}])", r); }
inline std::string WS(int r) { return r == 31 ? std::string("((uint32_t)c->sp)") : W(r); }
inline std::string R(bool sf, int r) { return sf ? X(r) : W(r); }
inline std::string RS(bool sf, int r) { return sf ? XS(r) : WS(r); }
inline const char* UT(bool sf) { return sf ? "uint64_t" : "uint32_t"; }
inline const char* ST(bool sf) { return sf ? "int64_t" : "int32_t"; }
inline int BITS(bool sf) { return sf ? 64 : 32; }

inline std::string setR(bool sf, int d, const std::string& e) {
    if (d == 31) return std::format("(void)({});", e);
    return sf ? std::format("c->x[{}] = (uint64_t)({});", d, e) : std::format("c->x[{}] = (uint32_t)({});", d, e);
}
inline std::string setRS(bool sf, int d, const std::string& e) {
    if (d == 31) return sf ? std::format("c->sp = (uint64_t)({});", e) : std::format("c->sp = (uint32_t)({});", e);
    return setR(sf, d, e);
}
inline std::string K(bool sf, uint64_t v) { return sf ? hex(v) : hex32((uint32_t)v); }

inline const char* mem_t(int bytes) {
    switch (bytes) {
    case 1: return "uint8_t";
    case 2: return "uint16_t";
    case 4: return "uint32_t";
    default: return "uint64_t";
    }
}

}  // namespace b3::util
