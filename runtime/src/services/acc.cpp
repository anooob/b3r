// acc:u0 / acc:u1 - user accounts. There is one local user, always open, without a linked
// Nintendo account (online features report that and stay off).
#include "../ipc.hpp"
#include "../runtime.hpp"

namespace rt {
namespace {

constexpr uint32_t R_ACC_NO_NETWORK_ACCOUNT = 0x1907C;  // account: (200 << 9) | 124

struct Uid {
    uint64_t lo = kUserIdLo, hi = kUserIdHi;
};
struct ProfileBase {
    Uid uid;
    uint64_t timestamp = 1600000000;
    char name[0x20] = "Player";
};
static_assert(sizeof(ProfileBase) == 0x38);

class Profile : public ServiceObject {
public:
    Profile() : ServiceObject("acc:IProfile") {
        on(0, "Get", [](IpcCtx& c) {
            uint8_t user_data[0x80] = {};
            c.write_out(0, user_data, sizeof user_data);
            c.push(ProfileBase{});
        });
        on(1, "GetBase", [](IpcCtx& c) { c.push(ProfileBase{}); });
        on(10, "GetImageSize", [](IpcCtx& c) { c.push<uint32_t>(0); });
        on(11, "LoadImage", [](IpcCtx& c) { c.push<uint32_t>(0); });
    }
};

class ManagerForApplication : public ServiceObject {
public:
    ManagerForApplication() : ServiceObject("acc:IManagerForApplication") {
        for (uint32_t id : {0u, 1u, 2u, 3u, 130u, 150u})
            on(id, "(no network account)", [](IpcCtx& c) { c.result = R_ACC_NO_NETWORK_ACCOUNT; });
        stub(160, "StoreOpenContext");
    }
};

class AccountService : public ServiceObject {
public:
    explicit AccountService(const char* n) : ServiceObject(n) {
        on(0, "GetUserCount", [](IpcCtx& c) { c.push<uint32_t>(1); });
        on(1, "GetUserExistence", [](IpcCtx& c) {
            auto lo = c.pop<uint64_t>(), hi = c.pop<uint64_t>();
            c.push<uint8_t>(lo == kUserIdLo && hi == kUserIdHi);
        });
        auto list = [](IpcCtx& c) {  // array of user ids, unused entries are zero
            std::vector<uint8_t> b(c.out_buf(0).size, 0);
            Uid u;
            if (b.size() >= sizeof u) std::memcpy(b.data(), &u, sizeof u);
            if (!b.empty()) c.write_out(0, b.data(), b.size());
        };
        on(2, "ListAllUsers", list);
        on(3, "ListOpenUsers", list);
        on(141, "ListQualifiedUsers", list);
        // Users handed over by a previous program of the same title: none on a normal launch. Reporting one
        // makes the game skip its title screen and wait forever in the chapter select scene.
        on(131, "ListOpenContextStoredUsers", [](IpcCtx& c) {
            std::vector<uint8_t> b(c.out_buf(0).size, 0);
            if (!b.empty()) c.write_out(0, b.data(), b.size());
        });
        on(4, "GetLastOpenedUser", [](IpcCtx& c) { c.push(Uid{}); });
        on(5, "GetProfile", [](IpcCtx& c) { c.push_object(std::make_shared<Profile>()); });
        on(50, "IsUserRegistrationRequestPermitted", [](IpcCtx& c) { c.push<uint8_t>(0); });
        on(51, "TrySelectUserWithoutInteraction", [](IpcCtx& c) { c.push(Uid{}); });
        for (uint32_t id : {100u, 140u, 160u}) stub(id, "InitializeApplicationInfo");
        on(101, "GetBaasAccountManagerForApplication",
           [](IpcCtx& c) { c.push_object(std::make_shared<ManagerForApplication>()); });
        on(102, "AuthenticateApplicationAsync", [](IpcCtx& c) { c.result = R_ACC_NO_NETWORK_ACCOUNT; });
        stub(110, "StoreSaveDataThumbnail");
        stub(111, "ClearSaveDataThumbnail");
        on(130, "LoadOpenContext", [](IpcCtx& c) { c.push_object(std::make_shared<ManagerForApplication>()); });
        on(150, "IsUserAccountSwitchLocked", [](IpcCtx& c) { c.push<uint8_t>(0); });
    }
};

const bool registered = [] {
    for (const char* n : {"acc:u0", "acc:u1"})
        register_service(n, [n] { return std::make_shared<AccountService>(n); });
    return true;
}();

}  // namespace
}  // namespace rt
