// Host input -> Switch Pro Controller state, through SDL3 (XInput, DualSense/DualShock, Switch Pro,
// generic HID pads, over USB or Bluetooth). Gamepad buttons map by position: the bottom button
// (Xbox A, PlayStation Cross) is the Switch's B. All open gamepads are merged. The keyboard only
// counts while the game window has the focus.
//
// SDL is only touched on the platform thread (platform.cpp), which calls input_update after each
// round of events; read_host_input hands out the latest snapshot.
#include "input.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <vector>

#include "runtime.hpp"

namespace rt {

enum : uint64_t {
    kA = 1 << 0, kB = 1 << 1, kX = 1 << 2, kY = 1 << 3, kStickL = 1 << 4, kStickR = 1 << 5, kL = 1 << 6, kR = 1 << 7,
    kZL = 1 << 8, kZR = 1 << 9, kPlus = 1 << 10, kMinus = 1 << 11, kLeft = 1 << 12, kUp = 1 << 13, kRight = 1 << 14,
    kDown = 1 << 15,
};

namespace {

std::mutex g_lock;
PadState g_latest;                // guarded by g_lock
std::vector<SDL_Gamepad*> g_pads;  // platform thread only

constexpr int32_t kDeadzone = 4000;
constexpr int16_t kTriggerPressed = 8000;  // of 32767

int32_t stick(int16_t v, bool flip) {
    int32_t a = std::clamp<int32_t>(flip ? -int32_t(v) : v, -32767, 32767);
    return a > kDeadzone || a < -kDeadzone ? a : 0;
}

// Keeps the stronger deflection when several devices move the same stick.
void merge_axis(int32_t& v, int32_t p) {
    if (std::abs(p) > std::abs(v)) v = p;
}

void read_gamepad(SDL_Gamepad* g, PadState& s) {
    static const struct { SDL_GamepadButton b; uint64_t n; } map[] = {
        {SDL_GAMEPAD_BUTTON_SOUTH, kB}, {SDL_GAMEPAD_BUTTON_EAST, kA}, {SDL_GAMEPAD_BUTTON_WEST, kY},
        {SDL_GAMEPAD_BUTTON_NORTH, kX}, {SDL_GAMEPAD_BUTTON_LEFT_STICK, kStickL},
        {SDL_GAMEPAD_BUTTON_RIGHT_STICK, kStickR}, {SDL_GAMEPAD_BUTTON_LEFT_SHOULDER, kL},
        {SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER, kR}, {SDL_GAMEPAD_BUTTON_START, kPlus}, {SDL_GAMEPAD_BUTTON_BACK, kMinus},
        {SDL_GAMEPAD_BUTTON_DPAD_LEFT, kLeft}, {SDL_GAMEPAD_BUTTON_DPAD_UP, kUp},
        {SDL_GAMEPAD_BUTTON_DPAD_RIGHT, kRight}, {SDL_GAMEPAD_BUTTON_DPAD_DOWN, kDown}};
    for (auto& m : map)
        if (SDL_GetGamepadButton(g, m.b)) s.buttons |= m.n;
    if (SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFT_TRIGGER) > kTriggerPressed) s.buttons |= kZL;
    if (SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) > kTriggerPressed) s.buttons |= kZR;
    // SDL's Y axes point down; the Switch's point up.
    merge_axis(s.lx, stick(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTX), false));
    merge_axis(s.ly, stick(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTY), true));
    merge_axis(s.rx, stick(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTX), false));
    merge_axis(s.ry, stick(SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_RIGHTY), true));
}

void read_keyboard(PadState& s) {
    const bool* k = SDL_GetKeyboardState(nullptr);
    const bool alt = k[SDL_SCANCODE_LALT] || k[SDL_SCANCODE_RALT];  // Alt+Enter is the fullscreen toggle
    // Scancodes: physical positions, so WASD stays WASD on other keyboard layouts.
    static const struct { SDL_Scancode sc; uint64_t n; } map[] = {
        {SDL_SCANCODE_SPACE, kB}, {SDL_SCANCODE_F, kX}, {SDL_SCANCODE_G, kY}, {SDL_SCANCODE_R, kStickL},
        {SDL_SCANCODE_T, kStickR}, {SDL_SCANCODE_Q, kL}, {SDL_SCANCODE_E, kR}, {SDL_SCANCODE_1, kZL},
        {SDL_SCANCODE_3, kZR}, {SDL_SCANCODE_ESCAPE, kPlus}, {SDL_SCANCODE_TAB, kMinus}, {SDL_SCANCODE_LEFT, kLeft},
        {SDL_SCANCODE_UP, kUp}, {SDL_SCANCODE_RIGHT, kRight}, {SDL_SCANCODE_DOWN, kDown}};
    for (auto& m : map)
        if (k[m.sc]) s.buttons |= m.n;
    if (k[SDL_SCANCODE_RETURN] && !alt) s.buttons |= kA;
    auto axis = [&](int32_t& v, SDL_Scancode neg, SDL_Scancode pos) {
        if (int d = int(k[pos]) - int(k[neg])) v = d * 32767;
    };
    axis(s.lx, SDL_SCANCODE_A, SDL_SCANCODE_D), axis(s.ly, SDL_SCANCODE_S, SDL_SCANCODE_W);
    axis(s.rx, SDL_SCANCODE_J, SDL_SCANCODE_L), axis(s.ry, SDL_SCANCODE_K, SDL_SCANCODE_I);
}

}  // namespace

void input_event(const SDL_Event& e) {
    if (e.type == SDL_EVENT_GAMEPAD_ADDED) {
        if (SDL_Gamepad* g = SDL_OpenGamepad(e.gdevice.which)) {
            g_pads.push_back(g);
            const char* name = SDL_GetGamepadName(g);
            log("[input] gamepad connected: %s", name ? name : "(unnamed)");
        } else {
            log("[input] cannot open gamepad: %s", SDL_GetError());
        }
    } else if (e.type == SDL_EVENT_GAMEPAD_REMOVED) {
        auto it = std::find_if(g_pads.begin(), g_pads.end(),
                               [&](SDL_Gamepad* g) { return SDL_GetGamepadID(g) == e.gdevice.which; });
        if (it != g_pads.end()) {
            const char* name = SDL_GetGamepadName(*it);
            log("[input] gamepad disconnected: %s", name ? name : "(unnamed)");
            SDL_CloseGamepad(*it);
            g_pads.erase(it);
        }
    }
}

void input_update(bool focused) {
    PadState s;
    for (SDL_Gamepad* g : g_pads) read_gamepad(g, s);
    if (focused) read_keyboard(s);
    static const bool log_input = std::getenv("B3_INPUT_LOG") != nullptr;
    std::lock_guard lk{g_lock};
    if (log_input && (s.buttons != g_latest.buttons || s.lx != g_latest.lx || s.ly != g_latest.ly ||
                      s.rx != g_latest.rx || s.ry != g_latest.ry))
        log("[input] buttons %04llx  L %6d %6d  R %6d %6d", (unsigned long long)s.buttons, s.lx, s.ly, s.rx, s.ry);
    g_latest = s;
}

PadState read_host_input() {
    PadState s;
    {
        std::lock_guard lk{g_lock};
        s = g_latest;
    }
    // B3_AUTO_PRESS=<hex button mask> taps buttons every two seconds in unattended test runs (1 = A, 400 = Plus).
    static const char* env = std::getenv("B3_AUTO_PRESS");
    static const uint64_t mask = env ? std::strtoull(env, nullptr, 16) : 0;
    using namespace std::chrono;
    if (mask && duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count() % 2000 < 150) s.buttons |= mask;
    // Sticks also count as buttons.
    auto dirs = [&](int32_t x, int32_t y, int first) {  // left, up, right, down
        if (x < -16000) s.buttons |= 1ull << first;
        if (y > 16000) s.buttons |= 1ull << (first + 1);
        if (x > 16000) s.buttons |= 1ull << (first + 2);
        if (y < -16000) s.buttons |= 1ull << (first + 3);
    };
    dirs(s.lx, s.ly, 16);
    dirs(s.rx, s.ry, 20);
    return s;
}

}  // namespace rt
