/* SIMD differential cases. Each s_* takes a seed, builds inputs deterministically,
 * runs vector code (portable clang vector extensions + auto-vectorised loops, which
 * become NEON on AArch64), and returns a 64-bit hash of all result bits.
 * Floating-point inputs stay finite and away from NaN so results are bit-exact.
 */
#include <stdint.h>

#define T __attribute__((noinline))

typedef float v4f __attribute__((vector_size(16)));
typedef float v2f __attribute__((vector_size(8)));
typedef double v2d __attribute__((vector_size(16)));
typedef int32_t v4i __attribute__((vector_size(16)));
typedef uint32_t v4u __attribute__((vector_size(16)));
typedef int16_t v8h __attribute__((vector_size(16)));
typedef uint16_t v8uh __attribute__((vector_size(16)));
typedef uint8_t v16b __attribute__((vector_size(16)));
typedef int8_t v16sb __attribute__((vector_size(16)));
typedef uint8_t v8b __attribute__((vector_size(8)));
typedef int64_t v2l __attribute__((vector_size(16)));
typedef uint64_t v2ul __attribute__((vector_size(16)));
typedef int32_t v2i __attribute__((vector_size(8)));
typedef int16_t v4h __attribute__((vector_size(8)));

static uint64_t rng(uint64_t* s) {
    *s ^= *s << 13; *s ^= *s >> 7; *s ^= *s << 17;
    return *s;
}
static float rf(uint64_t* s) { return (float)((int64_t)(rng(s) % 2000001) - 1000000) / 1024.0f; }
static double rd(uint64_t* s) { return (double)((int64_t)(rng(s) % 20000001) - 10000000) / 4096.0; }

static uint64_t mix(uint64_t h, uint64_t v) { return (h ^ v) * 0x100000001B3ull + (h >> 29); }
#define HASHV(h, v)                                                       \
    do {                                                                  \
        uint64_t _t[2];                                                   \
        __builtin_memcpy(_t, &(v), sizeof(v) < 16 ? sizeof(v) : 16);      \
        h = mix(h, _t[0]);                                                \
        if (sizeof(v) == 16) h = mix(h, _t[1]);                           \
    } while (0)

T uint64_t s_farith(uint64_t seed) {
    uint64_t s = seed | 1, h = 0;
    for (int k = 0; k < 8; k++) {
        v4f a = {rf(&s), rf(&s), rf(&s), rf(&s)}, b = {rf(&s), rf(&s) + 0.5f, rf(&s), rf(&s) - 3.0f};
        v4f r1 = a + b, r2 = a - b, r3 = a * b, r4 = a / (b * b + 1.0f);
        v4f r5 = __builtin_elementwise_fma(a, b, r1);
        v4f r6 = __builtin_elementwise_sqrt(a * a + 1.0f);
        v4f r7 = __builtin_elementwise_abs(r2) - __builtin_elementwise_maxnum(a, b) + __builtin_elementwise_minnum(a, b);
        v4f r8 = a * b[2] + b * a[1];
        HASHV(h, r1); HASHV(h, r2); HASHV(h, r3); HASHV(h, r4); HASHV(h, r5); HASHV(h, r6); HASHV(h, r7); HASHV(h, r8);
    }
    return h;
}

T uint64_t s_darith(uint64_t seed) {
    uint64_t s = seed | 1, h = 0;
    for (int k = 0; k < 8; k++) {
        v2d a = {rd(&s), rd(&s)}, b = {rd(&s), rd(&s) + 0.25};
        v2d r1 = a + b, r2 = a * b - a, r3 = a / (b * b + 2.0), r4 = __builtin_elementwise_fma(a, b, r1);
        v2d r5 = __builtin_elementwise_sqrt(a * a) + __builtin_elementwise_abs(b);
        HASHV(h, r1); HASHV(h, r2); HASHV(h, r3); HASHV(h, r4); HASHV(h, r5);
    }
    return h;
}

T uint64_t s_fcmp(uint64_t seed) {
    uint64_t s = seed | 1, h = 0;
    for (int k = 0; k < 8; k++) {
        v4f a = {rf(&s), rf(&s), 0.0f, rf(&s)}, b = {rf(&s), a[1], -0.0f, rf(&s)};
        v4i m1 = a < b, m2 = a >= b, m3 = a == b, m4 = a > 0.0f, m5 = a <= 0.0f;
        v4f sel = (v4f)((m1 & (v4i)a) | (~m1 & (v4i)b));
        HASHV(h, m1); HASHV(h, m2); HASHV(h, m3); HASHV(h, m4); HASHV(h, m5); HASHV(h, sel);
    }
    return h;
}

T uint64_t s_fconv(uint64_t seed) {
    uint64_t s = seed | 1, h = 0;
    for (int k = 0; k < 8; k++) {
        v4f a = {rf(&s), rf(&s), rf(&s), rf(&s)};
        v4i i = __builtin_convertvector(a, v4i);
        v4f back = __builtin_convertvector(i * 3 - 7, v4f);
        v4u u = __builtin_convertvector(a * a, v4u);
        v2d wide = __builtin_convertvector(__builtin_shufflevector(a, a, 1, 3), v2d);
        v2f nar = __builtin_convertvector(wide * 1.5, v2f);
        v4f fl = __builtin_elementwise_floor(a) + __builtin_elementwise_ceil(a) * 2.0f + __builtin_elementwise_trunc(a) * 4.0f +
                 __builtin_elementwise_round(a) * 8.0f;
        HASHV(h, i); HASHV(h, back); HASHV(h, u); HASHV(h, wide); HASHV(h, nar); HASHV(h, fl);
    }
    return h;
}

T uint64_t s_iarith(uint64_t seed) {
    uint64_t s = seed | 1, h = 0;
    for (int k = 0; k < 8; k++) {
        v4i a = {(int32_t)rng(&s), (int32_t)rng(&s), (int32_t)rng(&s), (int32_t)rng(&s)};
        v4i b = {(int32_t)rng(&s), (int32_t)rng(&s), 5, -9};
        v4u ua = (v4u)a, ub = (v4u)b;
        v4u r1 = ua + ub, r2 = ua - ub, r3 = ua * ub, r4 = (ua << 3) ^ (ub >> 7);
        v4i r5 = (a >> 5) + (b >> 31);
        v4i r6 = a < b, r7 = (v4i)(ua > ub), r8 = a == b;
        v4i r9 = __builtin_elementwise_max(a, b) - __builtin_elementwise_min(a, b);
        v4u r10 = __builtin_elementwise_max(ua, ub) ^ __builtin_elementwise_min(ua, ub);
        v4u r11 = (ua & ~ub) | (ua ^ ub);
        v4u r12 = ua << (ub & 31);
        HASHV(h, r1); HASHV(h, r2); HASHV(h, r3); HASHV(h, r4); HASHV(h, r5); HASHV(h, r6);
        HASHV(h, r7); HASHV(h, r8); HASHV(h, r9); HASHV(h, r10); HASHV(h, r11); HASHV(h, r12);
    }
    return h;
}

T uint64_t s_small(uint64_t seed) {
    uint64_t s = seed | 1, h = 0;
    for (int k = 0; k < 8; k++) {
        v8h a, b;
        v16b c, d;
        for (int i = 0; i < 8; i++) { a[i] = (int16_t)rng(&s); b[i] = (int16_t)rng(&s); }
        for (int i = 0; i < 16; i++) { c[i] = (uint8_t)rng(&s); d[i] = (uint8_t)rng(&s); }
        v8h r1 = a + b, r2 = a * b, r3 = a >> 3, r4 = a > b;
        v8uh r5 = __builtin_elementwise_add_sat((v8uh)a, (v8uh)b), r6 = __builtin_elementwise_sub_sat((v8uh)a, (v8uh)b);
        v8h r7 = __builtin_elementwise_add_sat(a, b), r8 = __builtin_elementwise_sub_sat(a, b);
        v16b r9 = c + d, r10 = c * d, r11 = __builtin_elementwise_max(c, d), r12 = c == d;
        v16b r13 = __builtin_elementwise_popcount(c);
        v16sb r14 = __builtin_elementwise_abs((v16sb)c);
        HASHV(h, r1); HASHV(h, r2); HASHV(h, r3); HASHV(h, r4); HASHV(h, r5); HASHV(h, r6); HASHV(h, r7);
        HASHV(h, r8); HASHV(h, r9); HASHV(h, r10); HASHV(h, r11); HASHV(h, r12); HASHV(h, r13); HASHV(h, r14);
    }
    return h;
}

T uint64_t s_shuffle(uint64_t seed) {
    uint64_t s = seed | 1, h = 0;
    for (int k = 0; k < 8; k++) {
        v4u a = {(uint32_t)rng(&s), (uint32_t)rng(&s), (uint32_t)rng(&s), (uint32_t)rng(&s)};
        v4u b = {(uint32_t)rng(&s), (uint32_t)rng(&s), (uint32_t)rng(&s), (uint32_t)rng(&s)};
        v16b c, d;
        for (int i = 0; i < 16; i++) { c[i] = (uint8_t)rng(&s); d[i] = (uint8_t)rng(&s); }
        v4u z1 = __builtin_shufflevector(a, b, 0, 4, 1, 5), z2 = __builtin_shufflevector(a, b, 2, 6, 3, 7);
        v4u u1 = __builtin_shufflevector(a, b, 0, 2, 4, 6), u2 = __builtin_shufflevector(a, b, 1, 3, 5, 7);
        v4u t1 = __builtin_shufflevector(a, b, 0, 4, 2, 6), t2 = __builtin_shufflevector(a, b, 1, 5, 3, 7);
        v4u e1 = __builtin_shufflevector(a, b, 1, 2, 3, 4), dup = __builtin_shufflevector(a, a, 2, 2, 2, 2);
        v4u rev = __builtin_shufflevector(a, a, 1, 0, 3, 2), ins = a;
        ins[2] = b[1];
        v16b perm = __builtin_shufflevector(c, d, 3, 17, 0, 31, 9, 9, 22, 1, 15, 2, 28, 5, 6, 19, 12, 0);
        v16b brev = __builtin_shufflevector(c, c, 7, 6, 5, 4, 3, 2, 1, 0, 15, 14, 13, 12, 11, 10, 9, 8);
        v2ul hi = __builtin_shufflevector((v2ul)a, (v2ul)b, 1, 3);
        HASHV(h, z1); HASHV(h, z2); HASHV(h, u1); HASHV(h, u2); HASHV(h, t1); HASHV(h, t2); HASHV(h, e1);
        HASHV(h, dup); HASHV(h, rev); HASHV(h, ins); HASHV(h, perm); HASHV(h, brev); HASHV(h, hi);
    }
    return h;
}

T uint64_t s_widen(uint64_t seed) {
    uint64_t s = seed | 1, h = 0;
    for (int k = 0; k < 8; k++) {
        v8h a;
        v16b c;
        v4i x;
        for (int i = 0; i < 8; i++) a[i] = (int16_t)rng(&s);
        for (int i = 0; i < 16; i++) c[i] = (uint8_t)rng(&s);
        for (int i = 0; i < 4; i++) x[i] = (int32_t)rng(&s);
        v4i lo = __builtin_convertvector(__builtin_shufflevector(a, a, 0, 1, 2, 3), v4i);
        v4i hi = __builtin_convertvector(__builtin_shufflevector(a, a, 4, 5, 6, 7), v4i);
        v8uh cl = __builtin_convertvector(__builtin_shufflevector(c, c, 0, 1, 2, 3, 4, 5, 6, 7), v8uh);
        v4h nar = __builtin_convertvector(x, v4h);
        v2l wl = __builtin_convertvector(__builtin_shufflevector(x, x, 2, 3), v2l);
        v4i prod = lo * hi;
        v2l lprod = __builtin_convertvector(__builtin_shufflevector(x, x, 0, 1), v2l) * wl;
        HASHV(h, lo); HASHV(h, hi); HASHV(h, cl); HASHV(h, nar); HASHV(h, wl); HASHV(h, prod); HASHV(h, lprod);
    }
    return h;
}

/* Auto-vectorised loops: reductions, interleaved (LD2/LD3/LD4) access, conversions. */
uint8_t g_px[4 * 64];
float g_f[3 * 64];
uint32_t g_out[64];
float g_fo[64];

T uint64_t s_loops(uint64_t seed) {
    uint64_t s = seed | 1, h = 0;
    for (int i = 0; i < 4 * 64; i++) g_px[i] = (uint8_t)rng(&s);
    for (int i = 0; i < 3 * 64; i++) g_f[i] = rf(&s);
    uint32_t sum = 0;
    uint8_t mx = 0;
    for (int i = 0; i < 4 * 64; i++) { sum += g_px[i]; mx = g_px[i] > mx ? g_px[i] : mx; }
    for (int i = 0; i < 64; i++)  /* RGBA -> luma, LD4 */
        g_out[i] = (uint32_t)g_px[4 * i] * 77u + (uint32_t)g_px[4 * i + 1] * 150u + (uint32_t)g_px[4 * i + 2] * 29u + g_px[4 * i + 3];
    for (int i = 0; i < 64; i++)  /* xyz -> length squared, LD3 */
        g_fo[i] = g_f[3 * i] * g_f[3 * i] + g_f[3 * i + 1] * g_f[3 * i + 1] + g_f[3 * i + 2] * g_f[3 * i + 2];
    int32_t isum = 0;
    for (int i = 0; i < 64; i++) isum += (int32_t)g_out[i] - (int32_t)(g_fo[i] > 1000.0f);
    uint32_t pop = 0;
    for (int i = 0; i < 64; i++) pop += (uint32_t)__builtin_popcount(g_out[i]);
    for (int i = 0; i < 64; i++) h = mix(h, g_out[i]);
    for (int i = 0; i < 64; i++) { uint32_t b; __builtin_memcpy(&b, &g_fo[i], 4); h = mix(h, b); }
    return mix(mix(mix(mix(h, sum), mx), (uint64_t)(uint32_t)isum), pop);
}
