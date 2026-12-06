// appletOE (application applet proxy) and apm (performance modes).
//
// The applet manager delivers messages to the application through
// ICommonStateGetter; at startup the application is told it is in focus.
#include <deque>

#include "../gpu/gpu.hpp"
#include "../ipc.hpp"
#include "../runtime.hpp"

namespace rt {
namespace {

constexpr uint32_t R_AM_NO_MESSAGES = 0x680;     // am: (3 << 9) | 128
constexpr uint32_t R_AM_NO_DATA_IN_CHANNEL = 0x480;  // am: (2 << 9) | 128

enum AppletMessage : uint32_t { kFocusStateChanged = 15, kOperationModeChanged = 30, kPerformanceModeChanged = 31 };

struct AppletState {
    std::deque<uint32_t> messages{kFocusStateChanged};
    std::shared_ptr<KEvent> message_event = std::make_shared<KEvent>();
    bool docked = true;
    uint8_t focus = 1;  // InFocus
    AppletState() { message_event->sig = true; }
};
AppletState& applet() {
    static AppletState s;
    return s;
}

uint32_t event_handle(const std::shared_ptr<KEvent>& e) { return kernel().new_handle(e); }
uint32_t new_event_handle() { return kernel().new_handle(std::make_shared<KEvent>()); }

class CommonStateGetter : public ServiceObject {
public:
    CommonStateGetter() : ServiceObject("am:ICommonStateGetter") {
        on(0, "GetEventHandle", [](IpcCtx& c) { c.copy_out.push_back(event_handle(applet().message_event)); });
        on(1, "ReceiveMessage", [](IpcCtx& c) {
            auto& a = applet();
            if (a.messages.empty()) { c.result = R_AM_NO_MESSAGES; return; }
            c.push<uint32_t>(a.messages.front());
            a.messages.pop_front();
            if (a.messages.empty()) kernel().clear_locked(*a.message_event);
        });
        on(5, "GetOperationMode", [](IpcCtx& c) { c.push<uint8_t>(applet().docked ? 1 : 0); });
        on(6, "GetPerformanceMode", [](IpcCtx& c) { c.push<uint32_t>(applet().docked ? 1 : 0); });
        on(8, "GetBootMode", [](IpcCtx& c) { c.push<uint8_t>(0); });
        on(9, "GetCurrentFocusState", [](IpcCtx& c) { c.push<uint8_t>(applet().focus); });
        stub(10, "RequestToAcquireSleepLock");
        on(50, "IsVrModeEnabled", [](IpcCtx& c) { c.push<uint8_t>(0); });
        stub(51, "SetVrModeEnabled");
        stub(53, "BeginVrModeEx");
        stub(54, "EndVrModeEx");
        on(55, "IsInControllerFirmwareUpdateSection", [](IpcCtx& c) { c.push<uint8_t>(0); });
        on(60, "GetDefaultDisplayResolution", [](IpcCtx& c) {
            bool d = applet().docked;
            c.push<int32_t>(d ? 1920 : 1280);
            c.push<int32_t>(d ? 1080 : 720);
        });
        on(61, "GetDefaultDisplayResolutionChangeEvent", [](IpcCtx& c) { c.copy_out.push_back(new_event_handle()); });
        stub(66, "SetCpuBoostMode");
        on(90, "GetAcquiredSleepLockEvent", [](IpcCtx& c) { c.copy_out.push_back(new_event_handle()); });
        on(300, "GetSettingsPlatformRegion", [](IpcCtx& c) { c.push<uint8_t>(1); });
        stub(900, "SetRequestExitToLibraryAppletAtExecuteNextProgramEnabled");
    }
};

// Display layers live in the GPU library; vi opens them by the id returned here.
uint64_t create_layer() {
    uint64_t layer = 0;
    kernel().unlocked([&] {
        gpu_start();
        layer = b3gpu_vi_create_layer();
    });
    return layer;
}

class SelfController : public ServiceObject {
public:
    SelfController() : ServiceObject("am:ISelfController") {
        on(0, "Exit", [](IpcCtx&) {
            log("[am] application requested exit");
            std::fflush(nullptr);
            std::_Exit(0);
        });
        for (auto [id, what] : std::initializer_list<std::pair<uint32_t, const char*>>{
                 {1, "LockExit"}, {2, "UnlockExit"}, {3, "EnterFatalSection"}, {4, "LeaveFatalSection"},
                 {10, "SetScreenShotPermission"}, {11, "SetOperationModeChangedNotification"},
                 {12, "SetPerformanceModeChangedNotification"}, {13, "SetFocusHandlingMode"},
                 {14, "SetRestartMessageEnabled"}, {16, "SetOutOfFocusSuspendingEnabled"},
                 {19, "SetAlbumImageOrientation"}, {50, "SetHandlesRequestToDisplay"},
                 {62, "SetIdleTimeDetectionExtension"}, {65, "ReportUserIsActive"}, {68, "SetAutoSleepDisabled"},
                 {100, "SetAlbumImageTakenNotificationEnabled"}, {110, "SetApplicationAlbumUserData"},
                 {130, "SetRecordVolumeMuted"}})  // during cutscenes; screen recording is not supported
            stub(id, what);
        on(9, "GetLibraryAppletLaunchableEvent", [](IpcCtx& c) {
            // Signalled by the system once library applets can be launched; applications wait on it.
            auto e = std::make_shared<KEvent>();
            e->sig = true;
            c.copy_out.push_back(kernel().new_handle(e));
        });
        on(40, "CreateManagedDisplayLayer", [](IpcCtx& c) { c.push<uint64_t>(create_layer()); });
        on(44, "CreateManagedDisplaySeparableLayer", [](IpcCtx& c) {
            c.push<uint64_t>(create_layer());  // display layer
            c.push<uint64_t>(0);  // recording layer (screen recording is not supported)
        });
        on(63, "GetIdleTimeDetectionExtension", [](IpcCtx& c) { c.push<uint32_t>(0); });
        on(91, "GetAccumulatedSuspendedTickChangedEvent", [](IpcCtx& c) { c.copy_out.push_back(new_event_handle()); });
    }
};

class WindowController : public ServiceObject {
public:
    WindowController() : ServiceObject("am:IWindowController") {
        on(1, "GetAppletResourceUserId", [](IpcCtx& c) { c.push<uint64_t>(0x51); });
        stub(10, "AcquireForegroundRights");
    }
};

class AudioController : public ServiceObject {
public:
    AudioController() : ServiceObject("am:IAudioController") {
        stub(0, "SetExpectedMasterVolume");
        on(1, "GetMainAppletExpectedMasterVolume", [](IpcCtx& c) { c.push<float>(1.0f); });
        on(2, "GetLibraryAppletExpectedMasterVolume", [](IpcCtx& c) { c.push<float>(1.0f); });
        stub(3, "ChangeMainAppletMasterVolume");
        stub(4, "SetTransparentVolumeRate");
    }
};

class DisplayController : public ServiceObject {
public:
    DisplayController() : ServiceObject("am:IDisplayController") {}
};

// ---------------------------------------------------------------- storages and library applets
using Bytes = std::shared_ptr<std::vector<uint8_t>>;

class StorageAccessor : public ServiceObject {
public:
    explicit StorageAccessor(Bytes d) : ServiceObject("am:IStorageAccessor"), d_(std::move(d)) {
        on(0, "GetSize", [this](IpcCtx& c) { c.push<int64_t>((int64_t)d_->size()); });
        on(10, "Write", [this](IpcCtx& c) {
            int64_t off = c.pop<int64_t>();
            auto in = c.read_in(0);
            if (off < 0 || (size_t)off + in.size() > d_->size()) { c.result = 0x1CA80; return; }  // am: out of bounds
            std::memcpy(d_->data() + off, in.data(), in.size());
        });
        on(11, "Read", [this](IpcCtx& c) {
            int64_t off = c.pop<int64_t>();
            if (off < 0 || (size_t)off > d_->size()) { c.result = 0x1CA80; return; }
            c.write_out(0, d_->data() + off, d_->size() - off);
        });
    }

private:
    Bytes d_;
};

class Storage : public ServiceObject {
public:
    explicit Storage(Bytes d) : ServiceObject("am:IStorage"), d_(std::move(d)) {
        on(0, "Open", [this](IpcCtx& c) { c.push_object(std::make_shared<StorageAccessor>(d_)); });
    }
    Bytes data() const { return d_; }

private:
    Bytes d_;
};

class LibraryAppletAccessor : public ServiceObject {
public:
    explicit LibraryAppletAccessor(uint32_t id) : ServiceObject("am:ILibraryAppletAccessor"), id_(id) {
        on(0, "GetAppletStateChangedEvent", [this](IpcCtx& c) { c.copy_out.push_back(kernel().new_handle(state_)); });
        on(1, "IsCompleted", [this](IpcCtx& c) { c.push<uint8_t>(done_ ? 1 : 0); });
        on(10, "Start", [this](IpcCtx&) {
            log("[am] library applet 0x%x started (completes immediately)", id_);
            if (id_ == 0x10) {  // player select: success + local user id
                auto out = std::make_shared<std::vector<uint8_t>>(0x18, 0);
                uint64_t v[3] = {0, kUserIdLo, kUserIdHi};
                std::memcpy(out->data(), v, sizeof v);
                out_.push_back(out);
            } else if (id_ == 0x0C) {  // controller support: ControllerSupportResultInfo, 1 player on No.1
                auto out = std::make_shared<std::vector<uint8_t>>(0x0C, 0);
                (*out)[0] = 1;  // player count
                uint32_t selected = 0, result = 0;
                std::memcpy(out->data() + 4, &selected, 4);
                std::memcpy(out->data() + 8, &result, 4);
                out_.push_back(out);
            }
            done_ = true;
            kernel().signal_locked(*state_);
        });
        stub(20, "RequestExit");
        stub(25, "Terminate");
        on(30, "GetResult", [](IpcCtx&) {});
        stub(50, "SetOutOfFocusApplicationSuspendingEnabled");
        on(100, "PushInData", [this](IpcCtx&) {});
        on(101, "PopOutData", [this](IpcCtx& c) {
            if (out_.empty()) { c.result = R_AM_NO_DATA_IN_CHANNEL; return; }
            c.push_object(std::make_shared<Storage>(out_.front()));
            out_.erase(out_.begin());
        });
        stub(102, "PushExtraStorage");
        stub(103, "PushInteractiveInData");
        on(104, "PopInteractiveOutData", [](IpcCtx& c) { c.result = R_AM_NO_DATA_IN_CHANNEL; });
        on(105, "GetPopOutDataEvent", [](IpcCtx& c) { c.copy_out.push_back(new_event_handle()); });
        on(106, "GetPopInteractiveOutDataEvent", [](IpcCtx& c) { c.copy_out.push_back(new_event_handle()); });
        stub(150, "RequestForAppletToGetForeground");
    }

private:
    uint32_t id_;
    bool done_ = false;
    std::shared_ptr<KEvent> state_ = std::make_shared<KEvent>();
    std::vector<Bytes> out_;
};

class LibraryAppletCreator : public ServiceObject {
public:
    LibraryAppletCreator() : ServiceObject("am:ILibraryAppletCreator") {
        on(0, "CreateLibraryApplet", [](IpcCtx& c) {
            uint32_t id = c.pop<uint32_t>(), mode = c.pop<uint32_t>();
            log("[am] CreateLibraryApplet(id 0x%x, mode %u)", id, mode);
            c.push_object(std::make_shared<LibraryAppletAccessor>(id));
        });
        on(10, "CreateStorage", [](IpcCtx& c) {
            int64_t size = c.pop<int64_t>();
            c.push_object(std::make_shared<Storage>(std::make_shared<std::vector<uint8_t>>((size_t)size, 0)));
        });
        on(11, "CreateTransferMemoryStorage", [](IpcCtx& c) {
            c.pop<uint8_t>();
            int64_t size = c.pop<int64_t>();
            c.push_object(std::make_shared<Storage>(std::make_shared<std::vector<uint8_t>>((size_t)size, 0)));
        });
    }
};

class DebugFunctions : public ServiceObject {
public:
    DebugFunctions() : ServiceObject("am:IDebugFunctions") {}
};

class ApplicationFunctions : public ServiceObject {
public:
    ApplicationFunctions() : ServiceObject("am:IApplicationFunctions") {
        on(1, "PopLaunchParameter", [this](IpcCtx& c) {
            // Kind 2: the user chosen before the launch. It can be read once.
            if (c.pop<uint32_t>() != 2 || user_popped_) { c.result = R_AM_NO_DATA_IN_CHANNEL; return; }
            user_popped_ = true;
            auto p = std::make_shared<std::vector<uint8_t>>(0x88, 0);
            uint32_t head[2] = {0xC79497CA, 1};
            uint64_t uid[2] = {kUserIdLo, kUserIdHi};
            std::memcpy(p->data(), head, sizeof head);
            std::memcpy(p->data() + 8, uid, sizeof uid);
            c.push_object(std::make_shared<Storage>(p));
        });
        on(20, "EnsureSaveData", [](IpcCtx& c) { c.push<uint64_t>(0); });
        on(21, "GetDesiredLanguage", [](IpcCtx& c) {
            uint64_t lang = 0;
            std::memcpy(&lang, "en-US", 5);
            c.push<uint64_t>(lang);
        });
        stub(22, "SetTerminateResult");
        on(23, "GetDisplayVersion", [](IpcCtx& c) {
            char v[16] = "1.0.0";
            for (int i = 0; i < 16; i++) c.push<char>(v[i]);
        });
        on(25, "ExtendSaveData", [](IpcCtx& c) { c.push<uint64_t>(0); });
        on(26, "GetSaveDataSize", [](IpcCtx& c) {
            c.push<uint64_t>(0x4000000);
            c.push<uint64_t>(0x4000000);
        });
        on(40, "NotifyRunning", [](IpcCtx& c) { c.push<uint8_t>(1); });
        on(50, "GetPseudoDeviceId", [](IpcCtx& c) {
            c.push<uint64_t>(0x0123456789ABCDEFull);
            c.push<uint64_t>(0xFEDCBA9876543210ull);
        });
        for (auto [id, what] : std::initializer_list<std::pair<uint32_t, const char*>>{
                 {66, "InitializeGamePlayRecording"}, {67, "SetGamePlayRecordingState"},
                 {90, "EnableApplicationCrashReport"}, {100, "InitializeApplicationCopyrightFrameBuffer"},
                 {101, "SetApplicationCopyrightImage"}, {102, "SetApplicationCopyrightVisibility"}})
            stub(id, what);
        on(110, "QueryApplicationPlayStatistics", [](IpcCtx& c) { c.push<uint32_t>(0); });
        on(130, "GetGpuErrorDetectedSystemEvent", [](IpcCtx& c) { c.copy_out.push_back(new_event_handle()); });
        on(140, "GetFriendInvitationStorageChannelEvent", [](IpcCtx& c) { c.copy_out.push_back(new_event_handle()); });
        on(150, "GetNotificationStorageChannelEvent", [](IpcCtx& c) { c.copy_out.push_back(new_event_handle()); });
    }

private:
    bool user_popped_ = false;
};

class ApplicationProxy : public ServiceObject {
public:
    ApplicationProxy() : ServiceObject("am:IApplicationProxy") {
        on(0, "GetCommonStateGetter", [](IpcCtx& c) { c.push_object(std::make_shared<CommonStateGetter>()); });
        on(1, "GetSelfController", [](IpcCtx& c) { c.push_object(std::make_shared<SelfController>()); });
        on(2, "GetWindowController", [](IpcCtx& c) { c.push_object(std::make_shared<WindowController>()); });
        on(3, "GetAudioController", [](IpcCtx& c) { c.push_object(std::make_shared<AudioController>()); });
        on(4, "GetDisplayController", [](IpcCtx& c) { c.push_object(std::make_shared<DisplayController>()); });
        on(11, "GetLibraryAppletCreator", [](IpcCtx& c) { c.push_object(std::make_shared<LibraryAppletCreator>()); });
        on(20, "GetApplicationFunctions", [](IpcCtx& c) { c.push_object(std::make_shared<ApplicationFunctions>()); });
        on(1000, "GetDebugFunctions", [](IpcCtx& c) { c.push_object(std::make_shared<DebugFunctions>()); });
    }
};

class ApplicationProxyService : public ServiceObject {
public:
    ApplicationProxyService() : ServiceObject("appletOE") {
        on(0, "OpenApplicationProxy", [](IpcCtx& c) { c.push_object(std::make_shared<ApplicationProxy>()); });
    }
};

// ---------------------------------------------------------------- apm
class ApmSession : public ServiceObject {
public:
    ApmSession() : ServiceObject("apm:ISession") {
        stub(0, "SetPerformanceConfiguration");
        on(1, "GetPerformanceConfiguration", [](IpcCtx& c) { c.push<uint32_t>(0x00020003); });
        stub(2, "SetCpuOverclockEnabled");
    }
};

class ApmService : public ServiceObject {
public:
    explicit ApmService(const char* n) : ServiceObject(n) {
        on(0, "OpenSession", [](IpcCtx& c) { c.push_object(std::make_shared<ApmSession>()); });
        on(1, "GetPerformanceMode", [](IpcCtx& c) { c.push<uint32_t>(applet().docked ? 1 : 0); });
        on(6, "IsCpuOverclockEnabled", [](IpcCtx& c) { c.push<uint8_t>(0); });
    }
};

const bool registered = [] {
    register_service("appletOE", [] { return std::make_shared<ApplicationProxyService>(); });
    register_service("apm", [] { return std::make_shared<ApmService>("apm"); });
    register_service("apm:am", [] { return std::make_shared<ApmService>("apm:am"); });
    return true;
}();

}  // namespace
}  // namespace rt
