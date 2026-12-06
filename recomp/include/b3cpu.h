/* b3cpu.h: ABI between recompiled code and the runtime.
 *
 * Every recompiled guest function is `void f_<ADDR>(CPU* c)`. Guest state lives in
 * CPU; guest memory is a flat block where guest address A is at c->mem + A.
 * Helpers here are small, always-inlined, and written in portable C so the same
 * generated code builds with clang on Windows and Linux.
 */
#ifndef B3CPU_H
#define B3CPU_H

#include <math.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

#define B3_INLINE static inline __attribute__((always_inline))

typedef union V128 {
    uint8_t b[16];
    uint16_t h[8];
    uint32_t s[4];
    uint64_t d[2];
    int8_t sb[16];
    int16_t sh[8];
    int32_t sw[4];
    int64_t sd[2];
    float f[4];
    double fd[2];
} V128;

typedef struct CPU {
    uint64_t x[32]; /* x[31] is never used: register 31 is XZR or SP depending on the instruction */
    uint64_t sp;
    V128 v[32];
    uint8_t n, z, c, v_; /* NZCV flags, each 0 or 1 */
    uint32_t fpcr, fpsr;
    uint64_t tpidr, tpidrro;
    uint64_t excl_addr, excl_val, excl_val2;
    int excl_valid;
    uint8_t* mem;
    void* user;      /* runtime-owned per-thread data */
    uint64_t dbg_fn; /* guest address of the most recently entered function (crash reports) */
} CPU;

typedef void (*b3_fn)(CPU*);

/* ---- linkage ----
 * The recompiled game code is a shared library (b3game.dll / libb3game.so) built on the user's
 * machine (B3_GAME). The runtime executable (b3port, B3_RUNTIME) exports the rt_* functions below
 * and loads the library at start-up. Bump B3_ABI_VERSION whenever CPU, B3Module or an rt_*
 * signature changes: the runtime refuses a game library built against another version. */
#define B3_ABI_VERSION 1
#if defined(B3_GAME) && defined(_WIN32)
#define B3_RT_API __declspec(dllimport)
#define B3_GAME_API __declspec(dllexport)
#elif defined(B3_RUNTIME) && defined(_WIN32)
#define B3_RT_API __declspec(dllexport)
#define B3_GAME_API
#elif defined(_WIN32)
#define B3_RT_API
#define B3_GAME_API
#else
#define B3_RT_API __attribute__((visibility("default")))
#define B3_GAME_API __attribute__((visibility("default")))
#endif

/* One recompiled module: its load address and a sorted table of guest address -> function. */
typedef struct B3Module {
    const char* name;
    uint64_t base;
    const uint64_t* addrs;
    b3_fn const* ptrs;
    const uint64_t* count;
} B3Module;
/* Exported by the game library: returns its module table and writes the module count and the
 * B3_ABI_VERSION it was built with. */
#define B3_GAME_ENTRY "b3_game_modules"
typedef const B3Module* (*b3_game_modules_fn)(int* count, int* abi_version);
/* Also exported: the build stamp `b3recomp build` wrote (the same text as b3game.stamp next to
 * the library). Its first line is "recomp <ID>", the build ID of the recompiler that made it. */
#define B3_GAME_INFO_ENTRY "b3_game_build_info"
typedef const char* (*b3_game_build_info_fn)(void);

/* ---- provided by the runtime ---- */
B3_RT_API void rt_call(CPU* c, uint64_t target);     /* indirect call (BLR) */
B3_RT_API void rt_dispatch(CPU* c, uint64_t target); /* indirect/unknown tail jump */
B3_RT_API void rt_unimpl(CPU* c, uint64_t pc, uint32_t insn);
B3_RT_API void rt_svc(CPU* c, uint32_t imm, uint64_t pc);
B3_RT_API void rt_brk(CPU* c, uint32_t imm, uint64_t pc);
B3_RT_API uint64_t rt_cntpct(CPU* c);
B3_RT_API uint64_t rt_sysreg_read(CPU* c, uint32_t key, uint64_t pc);
B3_RT_API void rt_sysreg_write(CPU* c, uint32_t key, uint64_t value, uint64_t pc);

/* ---- checking builds (b3recomp gen --check-calls): sp and x19-x29 must survive every call ---- */
B3_RT_API void rt_check_failed(CPU* c, const uint64_t* saved, uint64_t target, uint64_t ret);
B3_INLINE void b3_check_save(CPU* c, uint64_t* s) { memcpy(s, &c->x[19], 11 * 8); s[11] = c->sp; }
#define B3_CHECK_BEGIN uint64_t chk[12]; b3_check_save(c, chk);
#define B3_CHECK_END(target, ret) if (__builtin_expect(memcmp(chk, &c->x[19], 11 * 8) || chk[11] != c->sp, 0)) rt_check_failed(c, chk, target, ret);

/* ---- memory ---- */
#define B3_P(a) (c->mem + (a))
B3_INLINE uint8_t ld8(CPU* c, uint64_t a) { return *B3_P(a); }
B3_INLINE uint16_t ld16(CPU* c, uint64_t a) { uint16_t v; memcpy(&v, B3_P(a), 2); return v; }
B3_INLINE uint32_t ld32(CPU* c, uint64_t a) { uint32_t v; memcpy(&v, B3_P(a), 4); return v; }
B3_INLINE uint64_t ld64(CPU* c, uint64_t a) { uint64_t v; memcpy(&v, B3_P(a), 8); return v; }
B3_INLINE void st8(CPU* c, uint64_t a, uint8_t v) { *B3_P(a) = v; }
B3_INLINE void st16(CPU* c, uint64_t a, uint16_t v) { memcpy(B3_P(a), &v, 2); }
B3_INLINE void st32(CPU* c, uint64_t a, uint32_t v) { memcpy(B3_P(a), &v, 4); }
B3_INLINE void st64(CPU* c, uint64_t a, uint64_t v) { memcpy(B3_P(a), &v, 8); }
B3_INLINE V128 ldv(CPU* c, uint64_t a, int bytes) { V128 v = {{0}}; memcpy(&v, B3_P(a), bytes); return v; }
B3_INLINE void stv(CPU* c, uint64_t a, V128 v, int bytes) { memcpy(B3_P(a), &v, bytes); }

/* ---- integer helpers ---- */
B3_INLINE uint64_t adds64(CPU* c, uint64_t a, uint64_t b, unsigned cin) {
    unsigned __int128 s = (unsigned __int128)a + b + cin;
    uint64_t r = (uint64_t)s;
    c->n = r >> 63; c->z = r == 0; c->c = (uint8_t)(s >> 64); c->v_ = ((a ^ r) & (b ^ r)) >> 63;
    return r;
}
B3_INLINE uint32_t adds32(CPU* c, uint32_t a, uint32_t b, unsigned cin) {
    uint64_t s = (uint64_t)a + b + cin;
    uint32_t r = (uint32_t)s;
    c->n = r >> 31; c->z = r == 0; c->c = (uint8_t)(s >> 32); c->v_ = ((a ^ r) & (b ^ r)) >> 31;
    return r;
}
B3_INLINE uint64_t nz64(CPU* c, uint64_t r) { c->n = r >> 63; c->z = r == 0; c->c = 0; c->v_ = 0; return r; }
B3_INLINE uint32_t nz32(CPU* c, uint32_t r) { c->n = r >> 31; c->z = r == 0; c->c = 0; c->v_ = 0; return r; }
B3_INLINE void setnzcv(CPU* c, unsigned f) { c->n = (f >> 3) & 1; c->z = (f >> 2) & 1; c->c = (f >> 1) & 1; c->v_ = f & 1; }
B3_INLINE unsigned getnzcv(CPU* c) { return (c->n << 3) | (c->z << 2) | (c->c << 1) | c->v_; }

B3_INLINE int b3_cond(CPU* c, int k) {
    int r;
    switch (k >> 1) {
    case 0: r = c->z; break;
    case 1: r = c->c; break;
    case 2: r = c->n; break;
    case 3: r = c->v_; break;
    case 4: r = c->c && !c->z; break;
    case 5: r = c->n == c->v_; break;
    case 6: r = c->n == c->v_ && !c->z; break;
    default: r = 1; break;
    }
    if ((k & 1) && k != 15) r = !r;
    return r;
}

B3_INLINE uint64_t ror64(uint64_t x, unsigned s) { s &= 63; return s ? (x >> s) | (x << (64 - s)) : x; }
B3_INLINE uint32_t ror32(uint32_t x, unsigned s) { s &= 31; return s ? (x >> s) | (x << (32 - s)) : x; }
B3_INLINE uint64_t udiv64(uint64_t a, uint64_t b) { return b ? a / b : 0; }
B3_INLINE uint32_t udiv32(uint32_t a, uint32_t b) { return b ? a / b : 0; }
B3_INLINE uint64_t sdiv64(uint64_t a, uint64_t b) {
    int64_t x = (int64_t)a, y = (int64_t)b;
    if (!y) return 0;
    if (x == INT64_MIN && y == -1) return (uint64_t)INT64_MIN;
    return (uint64_t)(x / y);
}
B3_INLINE uint32_t sdiv32(uint32_t a, uint32_t b) {
    int32_t x = (int32_t)a, y = (int32_t)b;
    if (!y) return 0;
    if (x == INT32_MIN && y == -1) return (uint32_t)INT32_MIN;
    return (uint32_t)(x / y);
}
B3_INLINE uint64_t clz64(uint64_t x) { return x ? (uint64_t)__builtin_clzll(x) : 64; }
B3_INLINE uint32_t clz32(uint32_t x) { return x ? (uint32_t)__builtin_clz(x) : 32; }
B3_INLINE uint64_t cls64(uint64_t x) { return (uint64_t)__builtin_clzll((x ^ (x << 1)) | 1); }
B3_INLINE uint32_t cls32(uint32_t x) { return (uint32_t)__builtin_clz((x ^ (x << 1)) | 1); }
B3_INLINE uint64_t rbit64(uint64_t x) {
    x = ((x >> 1) & 0x5555555555555555ull) | ((x & 0x5555555555555555ull) << 1);
    x = ((x >> 2) & 0x3333333333333333ull) | ((x & 0x3333333333333333ull) << 2);
    x = ((x >> 4) & 0x0F0F0F0F0F0F0F0Full) | ((x & 0x0F0F0F0F0F0F0F0Full) << 4);
    return __builtin_bswap64(x);
}
B3_INLINE uint32_t rbit32(uint32_t x) { return (uint32_t)(rbit64(x) >> 32); }
B3_INLINE uint64_t rev16_64(uint64_t x) { return ((x >> 8) & 0x00FF00FF00FF00FFull) | ((x & 0x00FF00FF00FF00FFull) << 8); }
B3_INLINE uint64_t rev32_64(uint64_t x) { uint64_t r = __builtin_bswap64(x); return (r >> 32) | (r << 32); }
B3_INLINE uint64_t umulh(uint64_t a, uint64_t b) { return (uint64_t)(((unsigned __int128)a * b) >> 64); }
B3_INLINE uint64_t smulh(uint64_t a, uint64_t b) { return (uint64_t)(((__int128)(int64_t)a * (int64_t)b) >> 64); }

B3_INLINE uint32_t b3_crc32(uint32_t crc, uint64_t data, int bytes, uint32_t poly) {
    for (int i = 0; i < bytes; i++) {
        crc ^= (uint8_t)(data >> (8 * i));
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (poly & (0u - (crc & 1)));
    }
    return crc;
}

/* ---- exclusive monitor ---- */
#define B3_CAS(T, a, expp, desired) \
    __atomic_compare_exchange_n((T*)B3_P(a), (expp), (desired), 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)

/* ---- floating point ---- */
B3_INLINE void setf(CPU* c, int d, float x) { V128 t = {{0}}; t.f[0] = x; c->v[d] = t; }
B3_INLINE void setd(CPU* c, int d, double x) { V128 t = {{0}}; t.fd[0] = x; c->v[d] = t; }
B3_INLINE void setv32(CPU* c, int d, uint32_t x) { V128 t = {{0}}; t.s[0] = x; c->v[d] = t; }
B3_INLINE void setv64(CPU* c, int d, uint64_t x) { V128 t = {{0}}; t.d[0] = x; c->v[d] = t; }

B3_INLINE void fcmp_d(CPU* c, double a, double b) {
    if (a != a || b != b) setnzcv(c, 0x3);
    else if (a == b) setnzcv(c, 0x6);
    else if (a < b) setnzcv(c, 0x8);
    else setnzcv(c, 0x2);
}
B3_INLINE void fcmp_f(CPU* c, float a, float b) { fcmp_d(c, a, b); }

/* rounding modes: 0 nearest-even, 1 +inf, 2 -inf, 3 zero, 4 nearest-away */
B3_INLINE double b3_round_d(double x, int rm) {
    switch (rm) {
    case 1: return ceil(x);
    case 2: return floor(x);
    case 3: return trunc(x);
    case 4: return round(x);
    default: return rint(x); /* nearest-even in the default rounding mode */
    }
}
B3_INLINE float b3_round_f(float x, int rm) {
    switch (rm) {
    case 1: return ceilf(x);
    case 2: return floorf(x);
    case 3: return truncf(x);
    case 4: return roundf(x);
    default: return rintf(x);
    }
}
B3_INLINE int64_t f2s64(double x, int rm) {
    if (x != x) return 0;
    x = b3_round_d(x, rm);
    if (x >= 9223372036854775808.0) return INT64_MAX;
    if (x < -9223372036854775808.0) return INT64_MIN;
    return (int64_t)x;
}
B3_INLINE uint64_t f2u64(double x, int rm) {
    if (x != x) return 0;
    x = b3_round_d(x, rm);
    if (x >= 18446744073709551616.0) return UINT64_MAX;
    if (x <= 0) return 0;
    return (uint64_t)x;
}
B3_INLINE int32_t f2s32(double x, int rm) {
    if (x != x) return 0;
    x = b3_round_d(x, rm);
    if (x >= 2147483648.0) return INT32_MAX;
    if (x < -2147483648.0) return INT32_MIN;
    return (int32_t)x;
}
B3_INLINE uint32_t f2u32(double x, int rm) {
    if (x != x) return 0;
    x = b3_round_d(x, rm);
    if (x >= 4294967296.0) return UINT32_MAX;
    if (x <= 0) return 0;
    return (uint32_t)x;
}

/* ARM FMAX/FMIN: NaN in either input gives NaN; FMAXNM/FMINNM prefer the number. */
#define B3_FMINMAX(T, sfx)                                                                         \
    B3_INLINE T fmax_##sfx(T a, T b) {                                                             \
        if (a != a || b != b) return a + b;                                                        \
        if (a == 0 && b == 0) return signbit(a) ? b : a;                                           \
        return a > b ? a : b;                                                                      \
    }                                                                                              \
    B3_INLINE T fmin_##sfx(T a, T b) {                                                             \
        if (a != a || b != b) return a + b;                                                        \
        if (a == 0 && b == 0) return signbit(a) ? a : b;                                           \
        return a < b ? a : b;                                                                      \
    }                                                                                              \
    B3_INLINE T fmaxnm_##sfx(T a, T b) {                                                           \
        if (a != a && b == b) return b;                                                            \
        if (b != b && a == a) return a;                                                            \
        return fmax_##sfx(a, b);                                                                   \
    }                                                                                              \
    B3_INLINE T fminnm_##sfx(T a, T b) {                                                           \
        if (a != a && b == b) return b;                                                            \
        if (b != b && a == a) return a;                                                            \
        return fmin_##sfx(a, b);                                                                   \
    }
B3_FMINMAX(double, d)
B3_FMINMAX(float, f)

/* ---- Advanced SIMD lane helpers ---- */
B3_INLINE uint64_t b3_ushl(uint64_t x, int8_t s, int bits) {
    if (s >= bits || s <= -bits) return 0;
    return s >= 0 ? x << s : x >> -s;
}
B3_INLINE int64_t b3_sshl(int64_t x, int8_t s, int bits) {
    if (s >= bits) return 0;
    if (s <= -bits) return x < 0 ? -1 : 0;
    return s >= 0 ? (int64_t)((uint64_t)x << s) : x >> -s;
}
B3_INLINE int64_t b3_sat_s(__int128 x, int bits) {
    __int128 hi = ((__int128)1 << (bits - 1)) - 1, lo = -((__int128)1 << (bits - 1));
    return (int64_t)(x > hi ? hi : x < lo ? lo : x);
}
B3_INLINE uint64_t b3_sat_u(__int128 x, int bits) {
    __int128 hi = bits == 64 ? (__int128)UINT64_MAX : (((__int128)1 << bits) - 1);
    return (uint64_t)(x > hi ? hi : x < 0 ? 0 : x);
}
/* Rounding and saturating shifts by a signed per-lane amount (SRSHL/URSHL/SQSHL/UQSHL). */
B3_INLINE int64_t b3_srshl(int64_t x, int8_t s, int bits) {
    if (s >= 0) return b3_sshl(x, s, bits);
    int n = -s;
    if (n > 64) return 0;
    return (int64_t)(((__int128)x + ((__int128)1 << (n - 1))) >> n);
}
B3_INLINE uint64_t b3_urshl(uint64_t x, int8_t s, int bits) {
    if (s >= 0) return b3_ushl(x, s, bits);
    int n = -s;
    if (n > 64) return 0;
    return (uint64_t)((((unsigned __int128)x) + ((unsigned __int128)1 << (n - 1))) >> n);
}
B3_INLINE int64_t b3_sqshl(int64_t x, int8_t s, int bits) {
    if (s <= 0) return b3_sshl(x, s, bits);
    if (x == 0) return 0;
    if (s >= 64) return x < 0 ? b3_sat_s(-((__int128)1 << 100), bits) : b3_sat_s((__int128)1 << 100, bits);
    return b3_sat_s((__int128)x * ((__int128)1 << s), bits);
}
B3_INLINE uint64_t b3_uqshl(uint64_t x, int8_t s, int bits) {
    if (s <= 0) return b3_ushl(x, s, bits);
    uint64_t max = bits == 64 ? UINT64_MAX : ((1ull << bits) - 1);
    if (x == 0) return 0;
    if (s >= 64) return max;
    unsigned __int128 v = (unsigned __int128)x << s;
    return v > max ? max : (uint64_t)v;
}
B3_INLINE uint64_t b3_rshr_u(uint64_t x, int sh) { return (uint64_t)((((unsigned __int128)x) + ((unsigned __int128)1 << (sh - 1))) >> sh); }
B3_INLINE int64_t b3_rshr_s(int64_t x, int sh) { return (int64_t)((((__int128)x) + ((__int128)1 << (sh - 1))) >> sh); }

/* Reciprocal estimates: higher precision than the hardware's 8-bit tables (see TODO in docs). */
B3_INLINE float b3_frecpe_f(float x) { return 1.0f / x; }
B3_INLINE double b3_frecpe_d(double x) { return 1.0 / x; }
B3_INLINE float b3_frsqrte_f(float x) { return 1.0f / sqrtf(x); }
B3_INLINE double b3_frsqrte_d(double x) { return 1.0 / sqrt(x); }
B3_INLINE float b3_frecps_f(float a, float b) { return ((isinf(a) && b == 0) || (isinf(b) && a == 0)) ? 2.0f : fmaf(-a, b, 2.0f); }
B3_INLINE double b3_frecps_d(double a, double b) { return ((isinf(a) && b == 0) || (isinf(b) && a == 0)) ? 2.0 : fma(-a, b, 2.0); }
B3_INLINE float b3_frsqrts_f(float a, float b) { return ((isinf(a) && b == 0) || (isinf(b) && a == 0)) ? 1.5f : fmaf(-a, b, 3.0f) * 0.5f; }
B3_INLINE double b3_frsqrts_d(double a, double b) { return ((isinf(a) && b == 0) || (isinf(b) && a == 0)) ? 1.5 : fma(-a, b, 3.0) * 0.5; }
B3_INLINE float b3_fmulx_f(float a, float b) { return ((isinf(a) && b == 0) || (isinf(b) && a == 0)) ? copysignf(2.0f, a) * copysignf(1.0f, b) : a * b; }
B3_INLINE double b3_fmulx_d(double a, double b) { return ((isinf(a) && b == 0) || (isinf(b) && a == 0)) ? copysign(2.0, a) * copysign(1.0, b) : a * b; }

#ifdef __cplusplus
}
#endif
#endif
