// Host input -> Switch Pro Controller state. Gamepad buttons map by position (Xbox A and PlayStation
// Cross, the bottom button, are the Switch's B). The keyboard only counts while the game window has
// the focus. Gamepads: XInput, and Sony DualSense over USB or Bluetooth read as raw HID.
#include "input.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#include <xinput.h>
#include <hidsdi.h>
#include <setupapi.h>
#endif

namespace rt {

enum : uint64_t {
    kA = 1 << 0, kB = 1 << 1, kX = 1 << 2, kY = 1 << 3, kStickL = 1 << 4, kStickR = 1 << 5, kL = 1 << 6, kR = 1 << 7,
    kZL = 1 << 8, kZR = 1 << 9, kPlus = 1 << 10, kMinus = 1 << 11, kLeft = 1 << 12, kUp = 1 << 13, kRight = 1 << 14,
    kDown = 1 << 15,
};

#ifdef _WIN32
static void read_xinput(PadState& s) {
    using GetStateFn = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
    static const GetStateFn get = [] {
        HMODULE m = LoadLibraryA("xinput1_4.dll");
        if (!m) m = LoadLibraryA("xinput9_1_0.dll");
        return m ? (GetStateFn)(void*)GetProcAddress(m, "XInputGetState") : nullptr;
    }();
    // Asking for an absent controller is slow, so retry only now and then.
    static int skip = 0;
    if (!get || skip-- > 0) return;
    XINPUT_STATE x{};
    if (get(0, &x) != ERROR_SUCCESS) {
        skip = 500;
        return;
    }
    skip = 0;
    static const struct { WORD x; uint64_t n; } map[] = {
        {XINPUT_GAMEPAD_A, kB}, {XINPUT_GAMEPAD_B, kA}, {XINPUT_GAMEPAD_X, kY}, {XINPUT_GAMEPAD_Y, kX},
        {XINPUT_GAMEPAD_LEFT_THUMB, kStickL}, {XINPUT_GAMEPAD_RIGHT_THUMB, kStickR},
        {XINPUT_GAMEPAD_LEFT_SHOULDER, kL}, {XINPUT_GAMEPAD_RIGHT_SHOULDER, kR}, {XINPUT_GAMEPAD_START, kPlus},
        {XINPUT_GAMEPAD_BACK, kMinus}, {XINPUT_GAMEPAD_DPAD_LEFT, kLeft}, {XINPUT_GAMEPAD_DPAD_UP, kUp},
        {XINPUT_GAMEPAD_DPAD_RIGHT, kRight}, {XINPUT_GAMEPAD_DPAD_DOWN, kDown}};
    const XINPUT_GAMEPAD& g = x.Gamepad;
    for (auto& m : map)
        if (g.wButtons & m.x) s.buttons |= m.n;
    if (g.bLeftTrigger > 64) s.buttons |= kZL;
    if (g.bRightTrigger > 64) s.buttons |= kZR;
    auto axis = [](SHORT v) { return v > 4000 || v < -4000 ? std::max<int32_t>(v, -32767) : 0; };
    s.lx = axis(g.sThumbLX), s.ly = axis(g.sThumbLY), s.rx = axis(g.sThumbRX), s.ry = axis(g.sThumbRY);
}

// ---- DualSense: a reader thread keeps the latest report; read_dualsense merges it while it is fresh.
namespace ds {
std::mutex lock;
PadState latest;
std::chrono::steady_clock::time_point stamp;

// Opens the first DualSense (054C:0CE6) or DualSense Edge (054C:0DF2); sets *bt for Bluetooth and
// *len to the input report size.
HANDLE open_pad(bool* bt, DWORD* len) {
    GUID hid;
    HidD_GetHidGuid(&hid);
    HDEVINFO set = SetupDiGetClassDevsW(&hid, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return INVALID_HANDLE_VALUE;
    HANDLE found = INVALID_HANDLE_VALUE;
    SP_DEVICE_INTERFACE_DATA itf{sizeof(itf)};
    for (DWORD i = 0; found == INVALID_HANDLE_VALUE && SetupDiEnumDeviceInterfaces(set, nullptr, &hid, i, &itf); ++i) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &itf, nullptr, 0, &need, nullptr);
        std::vector<char> buf(need);
        auto* det = reinterpret_cast<SP_DEVICE_INTERFACE_DETAIL_DATA_W*>(buf.data());
        det->cbSize = sizeof(*det);
        if (!SetupDiGetDeviceInterfaceDetailW(set, &itf, det, need, nullptr, nullptr)) continue;
        HANDLE h = CreateFileW(det->DevicePath, GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        if (h == INVALID_HANDLE_VALUE) continue;
        HIDD_ATTRIBUTES a{sizeof(a)};
        PHIDP_PREPARSED_DATA pp = nullptr;
        HIDP_CAPS caps{};
        if (HidD_GetAttributes(h, &a) && a.VendorID == 0x054C && (a.ProductID == 0x0CE6 || a.ProductID == 0x0DF2) &&
            HidD_GetPreparsedData(h, &pp)) {
            if (HidP_GetCaps(pp, &caps) == HIDP_STATUS_SUCCESS && caps.InputReportByteLength >= 10) {
                // Bluetooth HID devices carry the HID service UUID in their path; their reports are 78 bytes
                *bt = wcsstr(det->DevicePath, L"00001124-0000-1000-8000-00805f9b34fb") != nullptr ||
                      caps.InputReportByteLength != 64;
                *len = caps.InputReportByteLength;
                found = h;
            }
            HidD_FreePreparsedData(pp);
        }
        if (found != h) CloseHandle(h);
    }
    SetupDiDestroyDeviceInfoList(set);
    return found;
}

// Report layouts: USB 0x01 and Bluetooth 0x31 share the full layout (sticks, triggers, counter,
// buttons); Bluetooth 0x01 is the short one (sticks, buttons, triggers) sent until extended reports
// are switched on.
bool parse(const uint8_t* r, DWORD n, bool bt, PadState& s) {
    uint8_t lx, ly, rx, ry, l2, r2, b0, b1;
    if (!bt && r[0] == 0x01 && n >= 11) {
        const uint8_t* b = r + 1;
        lx = b[0], ly = b[1], rx = b[2], ry = b[3], l2 = b[4], r2 = b[5], b0 = b[7], b1 = b[8];
    } else if (bt && r[0] == 0x31 && n >= 12) {
        const uint8_t* b = r + 2;
        lx = b[0], ly = b[1], rx = b[2], ry = b[3], l2 = b[4], r2 = b[5], b0 = b[7], b1 = b[8];
    } else if (bt && r[0] == 0x01 && n >= 10) {
        const uint8_t* b = r + 1;
        lx = b[0], ly = b[1], rx = b[2], ry = b[3], b0 = b[4], b1 = b[5], l2 = b[7], r2 = b[8];
    } else {
        return false;
    }
    s = {};
    static const uint64_t face[] = {kY, kB, kA, kX};  // square, cross, circle, triangle: by position
    for (int i = 0; i < 4; ++i)
        if (b0 & (0x10 << i)) s.buttons |= face[i];
    static const uint64_t hat[8] = {kUp, kUp | kRight, kRight, kRight | kDown, kDown, kDown | kLeft, kLeft, kLeft | kUp};
    if ((b0 & 0x0F) < 8) s.buttons |= hat[b0 & 0x0F];
    static const uint64_t rest[8] = {kL, kR, 0, 0, kMinus, kPlus, kStickL, kStickR};  // L1 R1 L2 R2 Create Options L3 R3
    for (int i = 0; i < 8; ++i)
        if (b1 & (1 << i)) s.buttons |= rest[i];
    if (l2 > 64) s.buttons |= kZL;
    if (r2 > 64) s.buttons |= kZR;
    auto axis = [](uint8_t v, bool flip) {
        int32_t a = std::clamp((int32_t(v) - 128) * 258, -32767, 32767);
        if (flip) a = -a;
        return a > 4000 || a < -4000 ? a : 0;
    };
    s.lx = axis(lx, false), s.ly = axis(ly, true), s.rx = axis(rx, false), s.ry = axis(ry, true);
    return true;
}

void thread_main() {
    for (;;) {
        bool bt = false;
        DWORD len = 0;
        HANDLE h = open_pad(&bt, &len);
        if (h == INVALID_HANDLE_VALUE) {
            std::this_thread::sleep_for(std::chrono::seconds(2));
            continue;
        }
        std::fprintf(stderr, "[input] DualSense connected (%s)\n", bt ? "Bluetooth" : "USB");
        // Exactly one report per read: with a larger buffer Windows may return several, oldest first.
        std::vector<uint8_t> report(len);
        uint8_t* buf = report.data();
        DWORD n = 0;
        while (ReadFile(h, buf, len, &n, nullptr)) {
            PadState s;
            if (!parse(buf, n, bt, s)) continue;
            static const bool log = std::getenv("B3_INPUT_LOG") != nullptr;
            if (log && (s.buttons != latest.buttons || (s.lx | s.ly | s.rx | s.ry) != 0))
                std::fprintf(stderr, "[input] buttons %04llx  L %6d %6d  R %6d %6d\n", (unsigned long long)s.buttons,
                             s.lx, s.ly, s.rx, s.ry);
            std::lock_guard g{lock};
            latest = s;
            stamp = std::chrono::steady_clock::now();
        }
        CloseHandle(h);
        std::fprintf(stderr, "[input] DualSense disconnected\n");
    }
}
}  // namespace ds

static void read_dualsense(PadState& s) {
    static std::once_flag started;
    std::call_once(started, [] { std::thread(ds::thread_main).detach(); });
    std::lock_guard g{ds::lock};
    if (std::chrono::steady_clock::now() - ds::stamp > std::chrono::milliseconds(500)) return;  // gone
    s.buttons |= ds::latest.buttons;
    auto merge = [](int32_t& v, int32_t p) { if (p) v = p; };
    merge(s.lx, ds::latest.lx), merge(s.ly, ds::latest.ly), merge(s.rx, ds::latest.rx), merge(s.ry, ds::latest.ry);
}

static void read_keyboard(PadState& s) {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    if (pid != GetCurrentProcessId()) return;
    auto down = [](int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; };
    static const struct { int vk; uint64_t n; } map[] = {
        {VK_RETURN, kA}, {VK_SPACE, kB}, {'F', kX}, {'G', kY}, {'R', kStickL}, {'T', kStickR}, {'Q', kL}, {'E', kR},
        {'1', kZL}, {'3', kZR}, {VK_ESCAPE, kPlus}, {VK_TAB, kMinus}, {VK_LEFT, kLeft}, {VK_UP, kUp},
        {VK_RIGHT, kRight}, {VK_DOWN, kDown}};
    for (auto& m : map)
        if (down(m.vk)) s.buttons |= m.n;
    auto axis = [&](int32_t& v, int neg, int pos) {
        if (int d = down(pos) - down(neg)) v = d * 32767;
    };
    axis(s.lx, 'A', 'D'), axis(s.ly, 'S', 'W'), axis(s.rx, 'J', 'L'), axis(s.ry, 'K', 'I');
}
#else
static void read_xinput(PadState&) {}
static void read_dualsense(PadState&) {}
static void read_keyboard(PadState&) {}
#endif

PadState read_host_input() {
    PadState s;
    read_xinput(s);
    read_dualsense(s);
    read_keyboard(s);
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
