// The game's frame timer, replaced so that the game keeps its normal speed at any frame rate.
//
// Once a frame the game's main loop (main+0x68B790) calls main+0xC2E8B0(timer, measure, fixed_step).
// Its result, the float at timer+0xE0, is the frame's step, which everything that moves with time is
// scaled by. With measure on (gameplay, menus) it is the time since the last call over the target
// frame time (timer+0xEC, 16.667 ms), and the game clamps it to 1..2:
//   - a frame shorter than 1/60 s still steps 1; the time it was early is carried and taken off the
//     next step, so game time never runs faster than 60 frames a second;
//   - a frame longer than 1/30 s steps only 2: below 30 fps the game slows down, and a hitch costs
//     all of its length.
// With measure off the step is fixed_step whatever the frame took: 1 in cutscenes, which the game
// runs at 30 fps (frame-rate mode 1), 4 on 15 fps loading screens. A cutscene frame that comes late
// slows the picture down while its sound plays on.
//
// The replacement keeps the game's code with other bounds: the measured step is at most max_step (4:
// full speed down to 15 fps) and at least 60 / frame_rate_limit (0.5 at 120 fps). A fixed step is
// scaled by the frame's time over the frame time of the game's frame-rate mode, with a carry like the
// game's, up to 15 fps too. Everything else is the game's: its own override (a float behind
// main+0x24E1D18), averaging over frames that had the override, and the measured carry.
//
// Recompiled code calls functions directly, so the compiled function's first bytes are overwritten
// with a jump to the replacement. Only done when the guest code is the one this was written for.
#include "frame_timing.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#include "memory.hpp"
#include "runtime.hpp"

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

namespace rt {
namespace {

constexpr uint64_t kTimerFn = 0xC2E8B0, kTimerFnSize = 0x12C;  // in main
constexpr uint64_t kTimerFnHash = 0xd6fcec2c2452a7deull;        // FNV-1a of its 300 bytes (v1.0)
constexpr uint64_t kOverridePtr = 0x24E1D18, kTickFreqPtr = 0x24E2A28;  // GOT slots in main

// Fields of the timer object.
constexpr uint64_t kLastTick = 0xD8, kStep = 0xE0, kCarry = 0xE4, kSum = 0xE8, kTargetMs = 0xEC, kLastMs = 0xF0,
                   kCount = 0xF4;

// The game's frame-rate mode (0: 60, 1: 30, 2: 15 fps; each frame is shown for 2^mode vsyncs), as
// main+0xD1B7E0 reads it.
constexpr uint64_t kFrameRatePtr = 0x24E3B18, kFrameRateMode = 0x50C;

uint64_t g_main = 0;
float g_min_step = 1.0f, g_max_step = 4.0f;
float g_fixed_carry = 0;  // as the game's carry, for fixed steps (only the main loop's thread uses it)

float rdf(uint64_t a) {
    float f;
    std::memcpy(&f, memory().ptr(a), 4);
    return f;
}
void wrf(uint64_t a, float f) { std::memcpy(memory().ptr(a), &f, 4); }
uint64_t rd64(uint64_t a) {
    uint64_t v;
    std::memcpy(&v, memory().ptr(a), 8);
    return v;
}
void wr64(uint64_t a, uint64_t v) { std::memcpy(memory().ptr(a), &v, 8); }
uint32_t rd32(uint64_t a) {
    uint32_t v;
    std::memcpy(&v, memory().ptr(a), 4);
    return v;
}
void wr32(uint64_t a, uint32_t v) { std::memcpy(memory().ptr(a), &v, 4); }

void frame_timer(CPU* c) {
    const uint64_t t = c->x[0];
    const bool measure = (uint32_t)c->x[1] != 0;
    const float fixed_step = c->v[0].f[0];
    const uint64_t now = system_tick(), last = rd64(t + kLastTick);
    if (last) {
        int64_t freq = (int64_t)rd64(rd64(g_main + kTickFreqPtr));
        if (freq <= 0) freq = 19200000;
        const float ms = (float)((double)(int64_t)(now - last) / (double)freq) * 1000.0f;
        wrf(t + kLastMs, ms);
        if (!measure) {
            // The step for a frame at the game's frame-rate mode, scaled by how long the frame took.
            const uint32_t mode = rd32(rd64(g_main + kFrameRatePtr) + kFrameRateMode);
            float scale = 1;
            if (mode <= 2 && fixed_step > 0) {
                const float frame_ms = rdf(t + kTargetMs) * (float)(1u << mode);
                scale = ms / frame_ms - g_fixed_carry;
                g_fixed_carry = 0;
                if (!(scale >= 1)) {
                    g_fixed_carry = (std::min)(1.0f, 1 - (std::max)(scale, 0.0f));
                    scale = 1;
                }
                scale = (std::min)(scale, (std::max)(1.0f, g_max_step / (float)(1u << mode)));
            }
            wrf(t + kStep, fixed_step * scale);
        } else {
            g_fixed_carry = 0;
            wrf(t + kSum, ms + rdf(t + kSum));
            wr32(t + kCount, rd32(t + kCount) + 1);
            const float override_step = rdf(rd64(g_main + kOverridePtr));
            if (override_step > 0) {
                wrf(t + kStep, override_step);
                wr32(t + kSum, 0);
                wr32(t + kCount, 0);
            } else if (const int32_t n = (int32_t)rd32(t + kCount); n >= 1) {
                const float carry = rdf(t + kCarry), sum = rdf(t + kSum);
                wr32(t + kCount, 0);
                wr32(t + kCarry, 0);
                wr32(t + kSum, 0);
                float step = sum / (float)n / rdf(t + kTargetMs) - carry;
                if (!(step >= 0)) step = 0;  // negative (or not a number)
                if (step < g_min_step) {
                    wrf(t + kCarry, g_min_step - step);
                    step = g_min_step;
                } else if (step > g_max_step) {
                    step = g_max_step;
                }
                wrf(t + kStep, step);
            }
        }
    }
    wr64(t + kLastTick, now);
}

uint64_t fnv1a(const uint8_t* p, size_t n) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

// Overwrites the start of compiled function `fn` with a jump to `to` (x86-64: mov rax, imm64; jmp rax).
bool detour(void* fn, void* to) {
#if defined(__x86_64__) || defined(_M_X64)
    uint8_t code[12] = {0x48, 0xB8, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xE0};
    std::memcpy(code + 2, &to, 8);
#ifdef _WIN32
    DWORD old = 0;
    if (!VirtualProtect(fn, sizeof code, PAGE_EXECUTE_READWRITE, &old)) return false;
    std::memcpy(fn, code, sizeof code);
    VirtualProtect(fn, sizeof code, old, &old);
    FlushInstructionCache(GetCurrentProcess(), fn, sizeof code);
#else
    const uintptr_t page = (uintptr_t)sysconf(_SC_PAGESIZE), a = (uintptr_t)fn & ~(page - 1);
    const size_t len = ((uintptr_t)fn + sizeof code - a + page - 1) & ~(page - 1);
    if (mprotect((void*)a, len, PROT_READ | PROT_WRITE | PROT_EXEC)) return false;
    std::memcpy(fn, code, sizeof code);
    mprotect((void*)a, len, PROT_READ | PROT_EXEC);
#endif
    return true;
#else
    (void)fn, (void)to;
    return false;
#endif
}

}  // namespace

void install_frame_timing(uint64_t main_base, int frame_rate_limit) {
    const uint64_t fn = main_base + kTimerFn;
    if (memory().query(fn).state == kFree || fnv1a(memory().ptr(fn), kTimerFnSize) != kTimerFnHash) {
        log("[timing] the game's frame timer is not where expected: game speed follows the frame rate as on the Switch");
        return;
    }
    g_main = main_base;
    // The frame-rate limit sets the smallest step: frames that come sooner than the limit allows
    // carry the difference, as the game does at 60.
    g_min_step = frame_rate_limit <= 0 ? 60.0f / 1000.0f : (std::min)(1.0f, 60.0f / (float)frame_rate_limit);
    if (const char* e = std::getenv("B3_MAX_FRAME_STEP")) {  // for testing other bounds
        const float v = std::strtof(e, nullptr);
        if (v >= 1 && v <= 60) g_max_step = v;
    }
    b3_fn compiled = lookup(fn);
    if (!compiled || !detour((void*)compiled, (void*)&frame_timer)) {
        log("[timing] cannot replace the game's frame timer: game speed follows the frame rate as on the Switch");
        return;
    }
    replace_function(fn, &frame_timer);
    log("[timing] game speed kept from %g to %g fps (steps %.3g..%g)", 60.0 / g_max_step, 60.0 / g_min_step,
        g_min_step, g_max_step);
}

}  // namespace rt
