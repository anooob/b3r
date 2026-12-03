// bsd:u / bsd:s - BSD sockets. The port runs offline: the client library initialises
// normally, and every attempt to create a socket fails with ENETDOWN, so network
// features report "no connection" instead of aborting.
#include "../ipc.hpp"
#include "../runtime.hpp"

namespace rt {
namespace {

constexpr int32_t kENETDOWN = 50;  // BSD errno numbering

class BsdService : public ServiceObject {
public:
    explicit BsdService(const char* n) : ServiceObject(n) {
        on(0, "RegisterClient", [](IpcCtx& c) { c.push<int32_t>(0); });
        stub(1, "StartMonitoring");
        auto fail = [](IpcCtx& c) {
            c.push<int32_t>(-1);
            c.push<int32_t>(kENETDOWN);
        };
        for (uint32_t id : {2u, 3u, 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u, 13u, 14u, 15u, 16u, 17u, 18u, 19u, 20u,
                            21u, 22u, 23u, 24u, 25u, 27u, 28u, 29u, 30u})
            on(id, "(socket call: network down)", fail);
        on(26, "Close", [](IpcCtx& c) {
            c.push<int32_t>(0);
            c.push<int32_t>(0);
        });
    }
};

class BsdConfig : public ServiceObject {
public:
    BsdConfig() : ServiceObject("bsdcfg") {}
};

class DnsResolver : public ServiceObject {
public:
    DnsResolver() : ServiceObject("sfdnsres") {
        // GetAddrInfoRequest(Ex) / GetHostByNameRequest(Ex): host not found
        for (uint32_t id : {2u, 3u, 6u, 12u, 13u, 14u})
            on(id, "(resolve: no network)", [](IpcCtx& c) {
                c.push<int32_t>(1);   // h_errno HOST_NOT_FOUND / EAI error
                c.push<int32_t>(-1);  // return code
                c.push<uint32_t>(0);  // output size
            });
    }
};

const bool registered = [] {
    register_service("bsd:u", [] { return std::make_shared<BsdService>("bsd:u"); });
    register_service("bsd:s", [] { return std::make_shared<BsdService>("bsd:s"); });
    register_service("bsdcfg", [] { return std::make_shared<BsdConfig>(); });
    register_service("sfdnsres", [] { return std::make_shared<DnsResolver>(); });
    return true;
}();

}  // namespace
}  // namespace rt
