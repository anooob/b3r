// Small services that report "nothing special": no network (nifm), parental controls (pctl) and
// add-on content (aoc:u, no DLC installed).
#include "../ipc.hpp"
#include "../runtime.hpp"

namespace rt {
namespace {

uint32_t new_event_handle() { return kernel().new_handle(std::make_shared<KEvent>()); }

class ParentalControl : public ServiceObject {
public:
    ParentalControl() : ServiceObject("pctl:IParentalControlService") {
        for (uint32_t id : {1u, 1001u, 1013u, 1064u, 1201u, 1206u, 1451u, 1452u, 1453u, 1454u})
            stub(id, "(no restriction)");
        for (uint32_t id : {1018u, 1031u, 1033u, 1034u, 1403u, 1424u, 1474u, 1475u})  // booleans: false
            on(id, "(false)", [](IpcCtx& c) { c.push<uint8_t>(0); });
        on(1065, "IsStereoVisionPermitted", [](IpcCtx& c) { c.push<uint8_t>(1); });
        on(1032, "GetSafetyLevel", [](IpcCtx& c) { c.push<uint32_t>(0); });
        on(1039, "GetFreeCommunicationApplicationListCount", [](IpcCtx& c) { c.push<uint32_t>(0); });
        on(1457, "GetPlayTimerEventToRequestSuspension", [](IpcCtx& c) { c.copy_out.push_back(new_event_handle()); });
        on(1432, "GetSynchronizationEvent", [](IpcCtx& c) { c.copy_out.push_back(new_event_handle()); });
        on(1471, "GetPlayTimerSpentTimeForTest", [](IpcCtx& c) { c.push<int64_t>(0); });
    }
};

class ParentalControlServiceFactory : public ServiceObject {
public:
    explicit ParentalControlServiceFactory(const char* n) : ServiceObject(n) {
        on(0, "CreateService", [](IpcCtx& c) { c.push_object(std::make_shared<ParentalControl>()); });
        on(1, "CreateServiceWithoutInitialize", [](IpcCtx& c) { c.push_object(std::make_shared<ParentalControl>()); });
    }
};

class AddOnContent : public ServiceObject {
public:
    AddOnContent() : ServiceObject("aoc:u") {
        on(2, "CountAddOnContent", [](IpcCtx& c) { c.push<uint32_t>(0); });
        on(3, "ListAddOnContent", [](IpcCtx& c) { c.push<uint32_t>(0); });
        on(5, "GetAddOnContentBaseId", [](IpcCtx& c) { c.push<uint64_t>(0x01004A4010FEB000ull); });
        stub(7, "PrepareAddOnContent");
        on(8, "GetAddOnContentListChangedEvent", [](IpcCtx& c) { c.copy_out.push_back(new_event_handle()); });
        on(9, "GetAddOnContentLostErrorCode", [](IpcCtx& c) { c.push<uint64_t>(0); });
        on(10, "GetAddOnContentListChangedEventWithProcessId", [](IpcCtx& c) { c.copy_out.push_back(new_event_handle()); });
        stub(11, "NotifyMountAddOnContent");
        stub(12, "NotifyUnmountAddOnContent");
        stub(50, "CheckAddOnContentMountStatus");
    }
};

// nifm - network connection manager: always offline.
constexpr uint32_t R_NIFM_NETWORK_DISABLED = 0x8AE6E;  // nifm: (1111 << 9) | 110

class NetworkRequest : public ServiceObject {
public:
    NetworkRequest() : ServiceObject("nifm:IRequest") {
        on(0, "GetRequestState", [](IpcCtx& c) { c.push<uint32_t>(1); });  // free: not submitted / refused
        on(1, "GetResult", [](IpcCtx& c) { c.result = R_NIFM_NETWORK_DISABLED; });
        on(2, "GetSystemEventReadableHandles", [this](IpcCtx& c) {
            c.copy_out.push_back(kernel().new_handle(state_));
            c.copy_out.push_back(new_event_handle());
        });
        on(4, "Submit", [this](IpcCtx&) { kernel().signal_locked(*state_); });  // refused at once
        stub(3, "Cancel");
        for (uint32_t id = 5; id <= 25; id++)
            if (id != 21 && id != 22) stub(id, "(request option)");
        on(21, "GetAppletInfo", [](IpcCtx& c) { c.result = R_NIFM_NETWORK_DISABLED; });
        on(22, "GetAdditionalInfo", [](IpcCtx& c) { c.result = R_NIFM_NETWORK_DISABLED; });
    }

private:
    std::shared_ptr<KEvent> state_ = std::make_shared<KEvent>();
};

class NetworkGeneral : public ServiceObject {
public:
    NetworkGeneral() : ServiceObject("nifm:IGeneralService") {
        on(1, "GetClientId", [](IpcCtx& c) {
            uint32_t id = 1;
            c.write_out(0, &id, sizeof id);
        });
        on(4, "CreateRequest", [](IpcCtx& c) { c.push_object(std::make_shared<NetworkRequest>()); });
        for (uint32_t id : {5u, 12u, 15u, 18u})
            on(id, "(connection details: no network)", [](IpcCtx& c) { c.result = R_NIFM_NETWORK_DISABLED; });
        for (uint32_t id : {17u, 20u, 21u, 22u}) on(id, "(false)", [](IpcCtx& c) { c.push<uint8_t>(0); });
    }
};

class NetworkManager : public ServiceObject {
public:
    explicit NetworkManager(const char* n) : ServiceObject(n) {
        for (uint32_t id : {4u, 5u})
            on(id, "CreateGeneralService", [](IpcCtx& c) { c.push_object(std::make_shared<NetworkGeneral>()); });
    }
};

// prepo - play reports (usage statistics): accepted and thrown away.
class PlayReport : public ServiceObject {
public:
    explicit PlayReport(const char* n) : ServiceObject(n) {
        for (uint32_t id = 10100; id <= 10107; id++) stub(id, "SaveReport");
        stub(10200, "RequestImmediateTransmission");
        on(10300, "GetTransmissionStatus", [](IpcCtx& c) { c.push<uint32_t>(0); });
        on(10400, "GetSystemSessionId", [](IpcCtx& c) { c.push<uint64_t>(0); });
        for (uint32_t id = 20100; id <= 20105; id++) stub(id, "SaveSystemReport");
    }
};

// mm:u - clock requests for the video and audio engines. Nothing to clock here: remember the last request.
class MultimediaClock : public ServiceObject {
public:
    MultimediaClock() : ServiceObject("mm:u") {
        stub(0, "InitializeOld");
        stub(1, "FinalizeOld");
        on(2, "SetAndWaitOld", [this](IpcCtx& c) { c.pop<uint32_t>(); hz_ = c.pop<uint32_t>(); });
        on(3, "GetOld", [this](IpcCtx& c) { c.push<uint32_t>(hz_); });
        on(4, "Initialize", [](IpcCtx& c) { c.push<uint32_t>(1); });  // request id
        stub(5, "Finalize");
        on(6, "SetAndWait", [this](IpcCtx& c) { c.pop<uint32_t>(); hz_ = c.pop<uint32_t>(); });
        on(7, "Get", [this](IpcCtx& c) { c.push<uint32_t>(hz_); });
    }
private:
    uint32_t hz_ = 0;
};

const bool registered = [] {
    for (const char* n : {"pctl", "pctl:a", "pctl:s", "pctl:r"})
        register_service(n, [n] { return std::make_shared<ParentalControlServiceFactory>(n); });
    register_service("mm:u", [] { return std::make_shared<MultimediaClock>(); });
    register_service("aoc:u", [] { return std::make_shared<AddOnContent>(); });
    for (const char* n : {"prepo:u", "prepo:a", "prepo:a2", "prepo:m", "prepo:s"})
        register_service(n, [n] { return std::make_shared<PlayReport>(n); });
    for (const char* n : {"nifm:u", "nifm:a", "nifm:s"})
        register_service(n, [n] { return std::make_shared<NetworkManager>(n); });
    return true;
}();

}  // namespace
}  // namespace rt
