/* Differential test cases: compiled natively AND for AArch64 (then recompiled).
 * Results must match bit-for-bit. Avoid C undefined behaviour so both builds
 * are guaranteed to compute the same thing.
 */
#include <stdint.h>

#define T __attribute__((noinline))

/* ---------------- integer arithmetic ---------------- */
T uint64_t t_add(uint64_t a, uint64_t b) { return a + b * 3 - (a >> 7); }
T uint64_t t_mulhi(uint64_t a, uint64_t b) { return (uint64_t)(((unsigned __int128)a * b) >> 64); }
T uint64_t t_smulhi(uint64_t a, uint64_t b) { return (uint64_t)(((__int128)(int64_t)a * (int64_t)b) >> 64); }
T uint64_t t_div(uint64_t a, uint64_t b) { return b ? a / b + a % b : 0; }
T uint64_t t_sdiv(uint64_t ua, uint64_t ub) {
    int64_t a = (int64_t)ua, b = (int64_t)ub;
    if (b == 0 || (a == INT64_MIN && b == -1)) return 0;
    return (uint64_t)(a / b) * 7 + (uint64_t)(a % b);
}
T uint32_t t_div32(uint32_t a, uint32_t b) { return b ? a / b + a % b : 1; }
T uint32_t t_sdiv32(uint32_t ua, uint32_t ub) {
    int32_t a = (int32_t)ua, b = (int32_t)ub;
    if (b == 0 || (a == INT32_MIN && b == -1)) return 2;
    return (uint32_t)(a / b) + (uint32_t)(a % b);
}
T uint64_t t_mul32(uint32_t a, uint32_t b) { return (uint64_t)a * b + (uint64_t)(int64_t)((int32_t)a * (int64_t)(int32_t)b) + (uint32_t)(a * b); }
T uint64_t t_u128(uint64_t a, uint64_t b) {
    unsigned __int128 x = ((unsigned __int128)a << 64) | b;
    x = x * 0x9E3779B97F4A7C15ull + a;
    x ^= x >> 37;
    x -= (unsigned __int128)b << 3;
    return (uint64_t)(x >> 64) ^ (uint64_t)x;
}

/* ---------------- bit manipulation ---------------- */
T uint64_t t_bits(uint64_t a) {
    return (uint64_t)__builtin_clzll(a | 1) + ((uint64_t)__builtin_ctzll(a | 0x8000000000000000ull) << 8) +
           (__builtin_bswap64(a) ^ (a << 13)) + ((a >> 17) | (a << 47));
}
T uint32_t t_bits32(uint32_t a) {
    return (uint32_t)__builtin_clz(a | 1) * 3 + __builtin_bswap32(a) + ((a >> 3) | (a << 29)) + (uint32_t)__builtin_ctz(a | 0x80000000u);
}
T uint64_t t_bitfield(uint64_t a, uint64_t b) {
    return ((a >> 5) & 0x3FF) | ((b & 0xFF) << 20) | ((uint64_t)(int64_t)(int8_t)a << 40) ^ ((uint64_t)(uint16_t)(b >> 9) << 3);
}
T uint64_t t_bfi(uint64_t a, uint64_t b) {
    a &= ~(0xFFull << 12);
    a |= (b & 0xFF) << 12;
    uint32_t w = (uint32_t)a;
    w = (w & ~0x7F0u) | ((uint32_t)(b >> 3) & 0x7F0u);
    return a ^ ((uint64_t)w << 32);
}
T uint64_t t_sext(uint64_t a) {
    return (uint64_t)((int64_t)(int8_t)a + (int64_t)(int16_t)(a >> 8) + (int64_t)(int32_t)(a >> 3));
}
T uint64_t t_logic(uint64_t a, uint64_t b) {
    return (a & ~b) ^ (a | (b << 7)) ^ ~(a ^ (b >> 3)) ^ (a & 0x00FF00FF00FF00FFull) ^ (b | 0xF0F0F0F0ull);
}
T uint64_t t_shiftv(uint64_t a, uint64_t s) {
    uint32_t w = (uint32_t)a;
    return (a << (s & 63)) ^ (a >> ((s + 5) & 63)) ^ (uint64_t)((int64_t)a >> (s & 63)) ^ (w << (s & 31)) ^
           (uint64_t)(uint32_t)((int32_t)w >> (s & 31));
}

/* ---------------- conditions ---------------- */
T uint64_t t_select(uint64_t ua, uint64_t ub) {
    int64_t a = (int64_t)ua, b = (int64_t)ub;
    uint64_t r = (uint64_t)(a < b ? a : b);
    r += a > 0 ? 1 : 0;
    r += a == b ? 100 : ~ua;
    r += (ua < ub) ? ub + 1 : (uint64_t)0 - ua;
    return r;
}
T uint64_t t_ccmp(uint64_t a, uint64_t b) { return ((a < b && b < 1000) || (a == 5 || b == 7)) ? a ^ b : a & b; }
T uint32_t t_ccmp32(uint32_t a, uint32_t b) { return ((int32_t)a > -5 && (int32_t)b <= 9) ? a + b : a - b; }
T uint64_t t_abs(uint64_t ua) { int64_t a = (int64_t)ua; return a < 0 ? (uint64_t)0 - ua : ua; }

/* ---------------- control flow ---------------- */
T uint64_t t_switch(uint32_t k, uint64_t a, uint64_t b) {
    switch (k) {
    case 0: return a + b;
    case 1: return a * b;
    case 2: return a ^ (b << 3);
    case 3: return a - b * 5;
    case 4: return (a >> 3) | b;
    case 5: return a & ~b;
    case 6: return a * 7 + b * 9;
    case 7: return (a << 11) ^ (b >> 2);
    case 9: return a / (b | 1);
    case 12: return ~a + b;
    default: return k * 3 + a;
    }
}
T uint64_t t_fib(uint32_t n) { return n < 2 ? n : t_fib(n - 1) + t_fib(n - 2); }

static T uint64_t op_a(uint64_t x) { return x * 3 + 1; }
static T uint64_t op_b(uint64_t x) { return x ^ 0xABCDEF; }
static T uint64_t op_c(uint64_t x) { return x >> 3; }
static T uint64_t op_d(uint64_t x) { return ~x; }
static uint64_t (*const ops[4])(uint64_t) = {op_a, op_b, op_c, op_d};
T uint64_t t_fnptr(uint32_t i, uint64_t x) { return ops[i & 3](x) + ops[(i + 1) & 3](x + 1); }

T uint64_t t_loop(uint64_t n) {
    uint64_t s = 0;
    for (uint64_t i = 0; i < (n & 1023); i++) s = s * 31 + (i ^ (s >> 5));
    return s;
}

/* ---------------- memory ---------------- */
uint64_t g_buf[64];
T uint64_t t_mem(uint64_t seed) {
    for (int i = 0; i < 64; i++) g_buf[i] = seed * (uint64_t)(i + 1) ^ (seed >> (i % 13));
    uint8_t* b = (uint8_t*)g_buf;
    uint16_t* h = (uint16_t*)g_buf;
    uint32_t* w = (uint32_t*)g_buf;
    uint64_t s = 0;
    for (int i = 0; i < 64; i++) s += g_buf[i] ^ b[i * 3] ^ h[i] ^ ((uint64_t)w[i * 2 + 1] << 7);
    b[5] = (uint8_t)s;
    h[9] = (uint16_t)(s >> 8);
    w[11] = (uint32_t)(s >> 3);
    return s + g_buf[1] + g_buf[2] + g_buf[5];
}

struct S { uint8_t a; int16_t b; uint32_t c; int64_t d; int8_t e; };
struct S g_s[8];
T uint64_t t_struct(uint64_t x) {
    for (int i = 0; i < 8; i++) {
        g_s[i].a = (uint8_t)(x >> i);
        g_s[i].b = (int16_t)(x >> (i * 3));
        g_s[i].c = (uint32_t)(x * (uint64_t)i);
        g_s[i].d = (int64_t)(x ^ (uint64_t)i);
        g_s[i].e = (int8_t)(x >> 50);
    }
    int64_t s = 0;
    for (int i = 0; i < 8; i++) s += g_s[i].a + g_s[i].b + (int64_t)g_s[i].c + g_s[i].d / 3 + g_s[i].e;
    return (uint64_t)s;
}

uint64_t g_atom;
uint32_t g_atom32;
T uint64_t t_atomic(uint64_t a) {
    g_atom = a;
    __atomic_fetch_add(&g_atom, 5, __ATOMIC_SEQ_CST);
    uint64_t e = a + 5;
    int ok = __atomic_compare_exchange_n(&g_atom, &e, a * 2, 0, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    g_atom32 = (uint32_t)a;
    uint32_t old = __atomic_exchange_n(&g_atom32, (uint32_t)(a >> 7), __ATOMIC_SEQ_CST);
    __atomic_fetch_or(&g_atom32, 0x100u, __ATOMIC_ACQ_REL);
    return g_atom + (uint64_t)ok * 1000 + old + __atomic_load_n(&g_atom32, __ATOMIC_ACQUIRE);
}

/* ---------------- floating point ---------------- */
T double t_fd(double a, double b) { return a * b + a / (b + 1.5) - __builtin_sqrt(a * a + b * b); }
T float t_ff(float a, float b) { return a * b - a / (b + 2.0f) + __builtin_sqrtf(a * a + b * b); }
T double t_fma(double a, double b, double c) { return __builtin_fma(a, b, c) - __builtin_fma(-a, c, b); }
T float t_fmaf(float a, float b, float c) { return __builtin_fmaf(a, b, c) + __builtin_fmaf(b, c, -a); }
T uint64_t t_f2i(double a) {
    return (uint64_t)(int64_t)a + (uint64_t)(int32_t)(a * 0.25) + (uint64_t)(uint32_t)(a < 0 ? -a : a) +
           (uint64_t)(int64_t)(float)a;
}
T double t_i2f(uint64_t a, uint64_t b) {
    return (double)(int64_t)a + (double)b * 0.5 + (float)(int32_t)a + (double)(uint32_t)b + (float)b;
}
T uint64_t t_fcmp(double a, double b) {
    return (uint64_t)(a < b) | ((uint64_t)(a == b) << 1) | ((uint64_t)(a > b) << 2) | ((uint64_t)(a <= b * 2) << 3) |
           ((uint64_t)(a != a) << 4) | ((uint64_t)(a >= 0.0) << 5);
}
T double t_round(double a) {
    return __builtin_floor(a) + __builtin_ceil(a) * 2 + __builtin_trunc(a) * 4 + __builtin_round(a) * 8 +
           __builtin_rint(a) * 16;
}
/* + 0.0 hides the sign of zero: C leaves fmin/fmax(-0, +0) unspecified, ARM does not */
T double t_minmax(double a, double b) { return __builtin_fmin(a, b) * 3 + __builtin_fmax(a, b) + 0.0; }
T float t_fconst(float a) { return a * 0.5f + 1.25f - (a > 3.0f ? 2.0f : -0.75f); }
T double t_fcvt(float a) { return (double)a * 1.1 + (float)((double)a * 3.3); }
T uint64_t t_fbits(float a, double b) {
    union { float f; uint32_t u; } x = {a};
    union { double d; uint64_t u; } y = {b};
    return x.u ^ (y.u << 1) ^ (uint64_t)(-b < 0);
}
T double t_fabs(double a, float b) { return __builtin_fabs(a) - (double)__builtin_fabsf(b) * -1.0 + __builtin_copysign(2.0, a); }
