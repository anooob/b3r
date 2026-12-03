// Service manager ("sm:") and the service registry.
#include <functional>
#include <map>

#include "../ipc.hpp"
#include "../runtime.hpp"

namespace rt {
namespace {

// Placeholder for services that are not implemented yet: the session opens, and the
// first command stops the run with the service name and command id (via ipc_process).
class UnimplementedService : public ServiceObject {
public:
    using ServiceObject::ServiceObject;
};

class SmService : public ServiceObject {
public:
    SmService() : ServiceObject("sm:") {
        stub(0, "RegisterClient");
        on(1, "GetServiceHandle", [](IpcCtx& c) {
            std::string name = c.pop_name8();
            log("[sm] GetServiceHandle(\"%s\")", name.c_str());
            c.push_object(make_service(name));
        });
        stub(4, "DetachClient");
    }
};

std::map<std::string, std::function<std::shared_ptr<ServiceObject>()>>& registry() {
    static std::map<std::string, std::function<std::shared_ptr<ServiceObject>()>> r;
    return r;
}

}  // namespace

void register_service(const std::string& name, std::function<std::shared_ptr<ServiceObject>()> f) { registry()[name] = std::move(f); }

std::shared_ptr<ServiceObject> make_service(const std::string& name) {
    auto it = registry().find(name);
    if (it != registry().end()) return it->second();
    log("[sm] service \"%s\" is not implemented yet (stub session)", name.c_str());
    return std::make_shared<UnimplementedService>(name);
}

std::shared_ptr<ServiceObject> make_named_port(const std::string& name) {
    if (name == "sm:") return std::make_shared<SmService>();
    return nullptr;
}

}  // namespace rt
