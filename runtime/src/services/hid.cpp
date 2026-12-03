// hid - input. The game polls controller state from the HID shared memory, where a thread
// publishes the host's input as a Pro Controller for player 1 (input.cpp).
#include <algorithm>
#include <chrono>
#include <mutex>
#include <thread>

#include "../input.hpp"
#include "../ipc.hpp"
#include "../runtime.hpp"

namespace rt {
namespace {

std::shared_ptr<KSharedMemory> hid_shm() {
    static auto s = std::make_shared<KSharedMemory>(0x40000);
    return s;
}
// Shared memory layout (nn::hid::detail::SharedMemoryFormat, offsets as in Eden's hid service).
constexpr size_t kNpad = 0x9A00, kNpadCondition = 0x3E200;  // player 1's entry; the global condition block
constexpr size_t kFullKeyLifo = kNpad + 0x28, kSystemExtLifo = kFullKeyLifo + 6 * 0x350;
constexpr int kLifoEntries = 17;

struct NpadState {
    int64_t sampling_number;
    uint64_t buttons;
    int32_t lx, ly, rx, ry;
    uint32_t attributes, reserved;
};
static_assert(sizeof(NpadState) == 0x28);

// Adds a state to a ring of 17 {sampling number, state} entries behind a 0x20-byte header. The SDK
// retries a read when an entry's number changed meanwhile or the states' own numbers are not consecutive.
void lifo_write(KSharedMemory& m, size_t lifo, int64_t n, NpadState s) {
    const int64_t tail = n % kLifoEntries;
    const size_t entry = lifo + 0x20 + (size_t)tail * (8 + sizeof s);
    s.sampling_number = n;
    m.put(entry + 8, s);
    m.put<int64_t>(entry, n);
    m.put<int64_t>(lifo + 0x08, kLifoEntries);
    m.put<int64_t>(lifo + 0x18, std::min<int64_t>(n, kLifoEntries - 1));
    m.put<int64_t>(lifo + 0x10, tail);
}

// One Pro Controller, always connected as player 1.
void start_pad_thread() {
    static std::once_flag once;
    std::call_once(once, [] {
        KSharedMemory& m = *hid_shm();
        const uint32_t color[3] = {0, 0xFF323232, 0xFFFFFFFF};  // valid, body, buttons
        m.put<uint32_t>(kNpad + 0x00, 1);                       // style: full key
        m.write(kNpad + 0x08, color, sizeof color);
        m.put<uint32_t>(kNpad + 0x4188, 1);                     // device type: full key
        m.put<uint64_t>(kNpad + 0x4190, 1u << 3 | 1u << 11 | 7u << 13);  // powered, vertical, plus/minus/d-pad usable
        m.put<uint32_t>(kNpad + 0x419C, 4);                     // battery full
        m.put<uint8_t>(kNpad + 0x41AC, 12);                     // Pro Controller
        const uint32_t condition[4] = {0, 1, 1, 1};
        m.write(kNpadCondition, condition, sizeof condition);
        std::thread([] {
            for (int64_t n = 1;; n++) {
                PadState p = read_host_input();
                NpadState s{0, p.buttons, p.lx, p.ly, p.rx, p.ry, 3 /* connected, wired */, 0};
                kernel().locked([&] {
                    lifo_write(*hid_shm(), kFullKeyLifo, n, s);
                    lifo_write(*hid_shm(), kSystemExtLifo, n, s);
                });
                std::this_thread::sleep_for(std::chrono::milliseconds(4));
            }
        }).detach();
    });
}

uint32_t new_event_handle() { return kernel().new_handle(std::make_shared<KEvent>()); }

class AppletResource : public ServiceObject {
public:
    AppletResource() : ServiceObject("hid:IAppletResource") {
        on(0, "GetSharedMemoryHandle", [](IpcCtx& c) {
            start_pad_thread();
            c.copy_out.push_back(kernel().new_handle(hid_shm()));
        });
    }
};

class ActiveVibrationDeviceList : public ServiceObject {
public:
    ActiveVibrationDeviceList() : ServiceObject("hid:IActiveVibrationDeviceList") { stub(0, "ActivateVibrationDevice"); }
};

class HidServer : public ServiceObject {
public:
    HidServer() : ServiceObject("hid") {
        on(0, "CreateAppletResource", [](IpcCtx& c) { c.push_object(std::make_shared<AppletResource>()); });
        for (auto [id, what] : std::initializer_list<std::pair<uint32_t, const char*>>{
                 {1, "ActivateDebugPad"}, {11, "ActivateTouchScreen"}, {21, "ActivateMouse"}, {31, "ActivateKeyboard"},
                 {32, "SendKeyboardLockKeyEvent"}, {40, "AcquireXpadIdEventHandle"}, {51, "ActivateXpad"},
                 {55, "GetXpadIds"}, {66, "StartSixAxisSensor"}, {67, "StopSixAxisSensor"},
                 {68, "IsSixAxisSensorFusionEnabled"}, {69, "EnableSixAxisSensorFusion"},
                 {70, "SetSixAxisSensorFusionParameters"}, {72, "ResetSixAxisSensorFusionParameters"},
                 {73, "SetAccelerometerParameters"}, {75, "ResetAccelerometerParameters"},
                 {76, "SetAccelerometerPlayMode"}, {78, "ResetAccelerometerPlayMode"}, {79, "SetGyroscopeZeroDriftMode"},
                 {81, "ResetGyroscopeZeroDriftMode"}, {84, "EnableSixAxisSensorUnalteredPassthrough"},
                 {91, "ActivateGesture"}, {100, "SetSupportedNpadStyleSet"}, {102, "SetSupportedNpadIdType"},
                 {103, "ActivateNpad"}, {104, "DeactivateNpad"}, {109, "ActivateNpadWithRevision"},
                 {120, "SetNpadJoyHoldType"}, {122, "SetNpadJoyAssignmentModeSingleByDefault"},
                 {123, "SetNpadJoyAssignmentModeSingle"}, {124, "SetNpadJoyAssignmentModeDual"},
                 {125, "MergeSingleJoyAsDualJoy"}, {126, "StartLrAssignmentMode"}, {127, "StopLrAssignmentMode"},
                 {128, "SetNpadHandheldActivationMode"}, {130, "SwapNpadAssignment"},
                 {133, "SetNpadJoyAssignmentModeSingleWithDestination"}, {134, "SetNpadAnalogStickUseCenterClamp"},
                 {135, "SetNpadCaptureButtonAssignment"}, {136, "ClearNpadCaptureButtonAssignment"},
                 {201, "SendVibrationValue"}, {206, "SendVibrationValues"}, {207, "SendVibrationGcErmCommand"},
                 {209, "BeginPermitVibrationSession"}, {210, "EndPermitVibrationSession"},
                 {300, "ActivateConsoleSixAxisSensor"}, {301, "StartConsoleSixAxisSensor"},
                 {302, "StopConsoleSixAxisSensor"}, {303, "ActivateSevenSixAxisSensor"},
                 {304, "StartSevenSixAxisSensor"}, {305, "StopSevenSixAxisSensor"},
                 {306, "InitializeSevenSixAxisSensor"}, {307, "FinalizeSevenSixAxisSensor"},
                 {310, "ResetSevenSixAxisSensorTimestamp"}, {400, "IsUsbFullKeyControllerEnabled"},
                 {1000, "SetNpadCommunicationMode"}, {1002, "SetTouchScreenConfiguration"}})
            stub(id, what);
        on(56, "ActivateJoyXpad", [](IpcCtx&) {});
        on(82, "IsSixAxisSensorAtRest", [](IpcCtx& c) { c.push<uint8_t>(1); });
        on(83, "IsFirmwareUpdateAvailableForSixAxisSensor", [](IpcCtx& c) { c.push<uint8_t>(0); });
        on(101, "GetSupportedNpadStyleSet", [](IpcCtx& c) { c.push<uint32_t>(0x1F); });
        on(106, "AcquireNpadStyleSetUpdateEventHandle", [](IpcCtx& c) {
            auto e = std::make_shared<KEvent>();
            e->sig = true;  // report the controller that is there from the start
            c.copy_out.push_back(kernel().new_handle(e));
        });
        on(108, "GetPlayerLedPattern", [](IpcCtx& c) { c.push<uint64_t>(1); });
        on(121, "GetNpadJoyHoldType", [](IpcCtx& c) { c.push<uint64_t>(1); });  // horizontal
        on(129, "GetNpadHandheldActivationMode", [](IpcCtx& c) { c.push<uint64_t>(0); });
        on(200, "GetVibrationDeviceInfo", [](IpcCtx& c) {
            c.push<uint32_t>(1);  // linear resonant actuator
            c.push<uint32_t>(0);  // position
        });
        on(202, "GetActualVibrationValue", [](IpcCtx& c) {
            c.push<float>(0); c.push<float>(160); c.push<float>(0); c.push<float>(320);
        });
        on(203, "CreateActiveVibrationDeviceList", [](IpcCtx& c) { c.push_object(std::make_shared<ActiveVibrationDeviceList>()); });
        on(208, "GetActualVibrationGcErmCommand", [](IpcCtx& c) { c.push<uint64_t>(0); });
        on(211, "IsVibrationDeviceMounted", [](IpcCtx& c) { c.push<uint8_t>(1); });
        on(212, "SendVibrationValueInBool", [](IpcCtx&) {});
        on(1001, "GetNpadCommunicationMode", [](IpcCtx& c) { c.push<uint64_t>(0); });
    }
};

class HidSys : public ServiceObject {
public:
    HidSys() : ServiceObject("hid:sys") {}
};

const bool registered = [] {
    register_service("hid", [] { return std::make_shared<HidServer>(); });
    register_service("hid:sys", [] { return std::make_shared<HidSys>(); });
    return true;
}();

}  // namespace
}  // namespace rt
