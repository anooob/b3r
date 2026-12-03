// Differential test harness: runs every case natively and through the recompiled
// AArch64 build with the same inputs and compares results bit-for-bit.
#include <cmath>
#include <csetjmp>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <string>
#include <vector>

#include "functions.h"
#include "symbols.h"

extern "C" {
extern jmp_buf b3_test_jmp;
extern char b3_test_msg[256];
#include "cases_decl.h"
}

static CPU g_cpu;
static std::vector<uint8_t> g_mem;
static std::vector<uint8_t> g_image;
static uint64_t g_failures = 0, g_checks = 0;
static int g_reported = 0;

static void reset_cpu() {
    std::memset(&g_cpu, 0, sizeof g_cpu);
    g_cpu.mem = g_mem.data();
    g_cpu.sp = (g_mem.size() - 0x1000) & ~0xFull;
    g_cpu.x[30] = 0xDEAD0000ull;
}

// Calls a guest function. Integer args go to x0.., FP args to v0.. (as their raw bits).
static bool guest(uint64_t addr, std::initializer_list<uint64_t> xs, std::initializer_list<double> ds,
                  std::initializer_list<float> fs) {
    reset_cpu();
    int i = 0;
    for (uint64_t x : xs) g_cpu.x[i++] = x;
    i = 0;
    for (double d : ds) g_cpu.v[i++].fd[0] = d;
    for (float f : fs) g_cpu.v[i++].f[0] = f;
    if (setjmp(b3_test_jmp)) return false;
    rt_call(&g_cpu, addr);
    return true;
}

static void report(const char* name, const std::string& args, const std::string& msg) {
    g_failures++;
    if (g_reported++ < 40) std::printf("FAIL %-12s %s: %s\n", name, args.c_str(), msg.c_str());
}

static std::string fmt_args(std::initializer_list<uint64_t> xs, std::initializer_list<double> ds = {}) {
    std::string s = "(";
    char b[64];
    for (uint64_t x : xs) { std::snprintf(b, sizeof b, "0x%llx,", (unsigned long long)x); s += b; }
    for (double d : ds) { std::snprintf(b, sizeof b, "%g,", d); s += b; }
    return s + ")";
}

static void check_x(const char* name, uint64_t addr, uint64_t native, std::initializer_list<uint64_t> xs,
                    std::initializer_list<double> ds = {}, std::initializer_list<float> fs = {}, int bits = 64) {
    g_checks++;
    if (!guest(addr, xs, ds, fs)) { report(name, fmt_args(xs, ds), b3_test_msg); return; }
    uint64_t mask = bits == 64 ? ~0ull : ((1ull << bits) - 1);
    if ((g_cpu.x[0] & mask) != (native & mask)) {
        char m[96];
        std::snprintf(m, sizeof m, "got 0x%llx expected 0x%llx", (unsigned long long)(g_cpu.x[0] & mask),
                      (unsigned long long)(native & mask));
        report(name, fmt_args(xs, ds), m);
    }
}

static bool same_d(double a, double b) {
    if (std::isnan(a) && std::isnan(b)) return true;
    uint64_t x, y;
    std::memcpy(&x, &a, 8);
    std::memcpy(&y, &b, 8);
    return x == y;
}

static void check_d(const char* name, uint64_t addr, double native, std::initializer_list<uint64_t> xs,
                    std::initializer_list<double> ds, std::initializer_list<float> fs = {}) {
    g_checks++;
    if (!guest(addr, xs, ds, fs)) { report(name, fmt_args(xs, ds), b3_test_msg); return; }
    if (!same_d(g_cpu.v[0].fd[0], native)) {
        char m[96];
        std::snprintf(m, sizeof m, "got %.17g expected %.17g", g_cpu.v[0].fd[0], native);
        report(name, fmt_args(xs, ds), m);
    }
}

static void check_f(const char* name, uint64_t addr, float native, std::initializer_list<float> fs) {
    g_checks++;
    if (!guest(addr, {}, {}, fs)) { report(name, "(floats)", b3_test_msg); return; }
    if (!same_d(g_cpu.v[0].f[0], native)) {
        char m[96];
        std::snprintf(m, sizeof m, "got %.9g expected %.9g", g_cpu.v[0].f[0], native);
        report(name, "(floats)", m);
    }
}

int main(int argc, char** argv) {
    // Guest memory: the AArch64 image at its link address, plus a stack.
    FILE* f = std::fopen(argv[1], "rb");
    if (!f) { std::printf("cannot open image\n"); return 2; }
    std::fseek(f, 0, SEEK_END);
    g_image.resize(std::ftell(f));
    std::fseek(f, 0, SEEK_SET);
    std::fread(g_image.data(), 1, g_image.size(), f);
    std::fclose(f);
    g_mem.assign(B3_IMAGE_BASE + g_image.size() + (4u << 20), 0);
    std::memcpy(g_mem.data() + B3_IMAGE_BASE, g_image.data(), g_image.size());

    std::vector<uint64_t> v = {0, 1, 2, 3, 5, 7, 31, 0xFF, 0x100, 0x7FFF, 0x8000, 0xFFFF, 0x12345678,
                               0x7FFFFFFF, 0x80000000ull, 0xFFFFFFFFull, 0x100000000ull, 0x7FFFFFFFFFFFFFFFull,
                               0x8000000000000000ull, 0xFFFFFFFFFFFFFFFFull, 0xDEADBEEFCAFEBABEull};
    uint64_t r = 0x9E3779B97F4A7C15ull;
    for (int i = 0; i < 12; i++) { r ^= r << 13; r ^= r >> 7; r ^= r << 17; v.push_back(r); v.push_back(r >> (i * 5)); }

    std::vector<double> d = {0.0, -0.0, 1.0, -1.0, 0.5, -2.5, 3.75, 1e10, -1e-3, 123456.789, 2.5, 1e300,
                             -7.5e-310, NAN, INFINITY, -INFINITY, 0.49999999999999994, 4503599627370497.0};
    std::vector<double> din = {0.0, -0.0, 1.0, -1.0, 0.5, -2.5, 3.75, 1e8, -1e-3, 123456.789, 2.5, -1.5e9, 7.9e8};

#define X1(fn, bits) for (auto a : v) check_x(#fn, SYM_##fn, (uint64_t)fn(a), {a}, {}, {}, bits)
#define X2(fn, bits) for (auto a : v) for (auto b : v) check_x(#fn, SYM_##fn, (uint64_t)fn(a, b), {a, b}, {}, {}, bits)

    X2(t_add, 64); X2(t_mulhi, 64); X2(t_smulhi, 64); X2(t_div, 64); X2(t_sdiv, 64);
    for (auto a : v) for (auto b : v) check_x("t_div32", SYM_t_div32, t_div32((uint32_t)a, (uint32_t)b), {a, b}, {}, {}, 32);
    for (auto a : v) for (auto b : v) check_x("t_sdiv32", SYM_t_sdiv32, t_sdiv32((uint32_t)a, (uint32_t)b), {a, b}, {}, {}, 32);
    for (auto a : v) for (auto b : v) check_x("t_mul32", SYM_t_mul32, t_mul32((uint32_t)a, (uint32_t)b), {a, b});
    X2(t_u128, 64);
    X1(t_bits, 64);
    for (auto a : v) check_x("t_bits32", SYM_t_bits32, t_bits32((uint32_t)a), {a}, {}, {}, 32);
    X2(t_bitfield, 64); X2(t_bfi, 64); X1(t_sext, 64); X2(t_logic, 64); X2(t_shiftv, 64);
    X2(t_select, 64); X2(t_ccmp, 64);
    for (auto a : v) for (auto b : v) check_x("t_ccmp32", SYM_t_ccmp32, t_ccmp32((uint32_t)a, (uint32_t)b), {a, b}, {}, {}, 32);
    X1(t_abs, 64);
    for (uint32_t k = 0; k < 16; k++)
        for (auto a : v) check_x("t_switch", SYM_t_switch, t_switch(k, a, a * 3 + 1), {k, a, a * 3 + 1});
    for (uint32_t n = 0; n < 20; n++) check_x("t_fib", SYM_t_fib, t_fib(n), {n});
    for (uint32_t i = 0; i < 8; i++) for (auto a : v) check_x("t_fnptr", SYM_t_fnptr, t_fnptr(i, a), {i, a});
    X1(t_loop, 64); X1(t_mem, 64); X1(t_struct, 64); X1(t_atomic, 64);

    for (auto a : d) for (auto b : d) check_d("t_fd", SYM_t_fd, t_fd(a, b), {}, {a, b});
    for (auto a : d) for (auto b : d) check_f("t_ff", SYM_t_ff, t_ff((float)a, (float)b), {(float)a, (float)b});
    for (auto a : d) for (auto b : d) check_d("t_fma", SYM_t_fma, t_fma(a, b, a * 0.75), {}, {a, b, a * 0.75});
    for (auto a : d) for (auto b : d) check_f("t_fmaf", SYM_t_fmaf, t_fmaf((float)a, (float)b, (float)(b - a)), {(float)a, (float)b, (float)(b - a)});
    for (auto a : din) check_x("t_f2i", SYM_t_f2i, t_f2i(a), {}, {a});
    for (auto a : v) for (auto b : v) check_d("t_i2f", SYM_t_i2f, t_i2f(a, b), {a, b}, {});
    for (auto a : d) for (auto b : d) check_x("t_fcmp", SYM_t_fcmp, t_fcmp(a, b), {}, {a, b});
    for (auto a : d) check_d("t_round", SYM_t_round, t_round(a), {}, {a});
    for (auto a : d) for (auto b : d) check_d("t_minmax", SYM_t_minmax, t_minmax(a, b), {}, {a, b});
    for (auto a : d) check_f("t_fconst", SYM_t_fconst, t_fconst((float)a), {(float)a});
    for (auto a : d) check_d("t_fcvt", SYM_t_fcvt, t_fcvt((float)a), {}, {}, {(float)a});
    for (auto a : d) for (auto b : d) {
        g_checks++;
        uint64_t nat = t_fbits((float)a, b);
        reset_cpu();
        g_cpu.v[0].f[0] = (float)a;
        g_cpu.v[1].fd[0] = b;
        if (setjmp(b3_test_jmp)) { report("t_fbits", "", b3_test_msg); continue; }
        rt_call(&g_cpu, SYM_t_fbits);
        if (g_cpu.x[0] != nat) report("t_fbits", fmt_args({}, {a, b}), "mismatch");
    }
    for (auto a : d) for (auto b : d) {
        g_checks++;
        double nat = t_fabs(a, (float)b);
        reset_cpu();
        g_cpu.v[0].fd[0] = a;
        g_cpu.v[1].f[0] = (float)b;
        if (setjmp(b3_test_jmp)) { report("t_fabs", "", b3_test_msg); continue; }
        rt_call(&g_cpu, SYM_t_fabs);
        if (!same_d(g_cpu.v[0].fd[0], nat)) report("t_fabs", fmt_args({}, {a, b}), "mismatch");
    }

    // SIMD cases: uint64_t s_xxx(uint64_t seed) returning a hash of all result lanes.
    uint64_t simd_before = g_checks;
#define S(fn) for (uint64_t seed = 1; seed < 200; seed += 7) check_x(#fn, SYM_##fn, fn(seed * 0x9E3779B97F4A7C15ull), {seed * 0x9E3779B97F4A7C15ull});
#include "simd_list.h"
#undef S
    std::printf("simd: %llu checks\n", (unsigned long long)(g_checks - simd_before));

    std::printf("%llu checks, %llu failures\n", (unsigned long long)g_checks, (unsigned long long)g_failures);
    return g_failures ? 1 : 0;
}
