// lm: log manager. ILogger::Log receives binary log packets; printable text from
// them is forwarded to the runtime log (useful while bringing the game up).
#include "../ipc.hpp"
#include "../runtime.hpp"

namespace rt {
namespace {

class Logger : public ServiceObject {
public:
    Logger() : ServiceObject("lm:ILogger") {
        on(0, "Log", [](IpcCtx& c) {
            auto pkt = c.read_in(0);
            std::string text;
            for (uint8_t ch : pkt) {
                if (ch >= 0x20 && ch < 0x7F) text += (char)ch;
                else if (!text.empty() && text.back() != ' ') text += ' ';
            }
            if (text.size() > 2) log("[guest log] %s", text.c_str());
        });
        stub(1, "SetDestination");
    }
};

class LogService : public ServiceObject {
public:
    LogService() : ServiceObject("lm") {
        on(0, "OpenLogger", [](IpcCtx& c) { c.push_object(std::make_shared<Logger>()); });
    }
};

const bool registered = (register_service("lm", [] { return std::make_shared<LogService>(); }), true);

}  // namespace
}  // namespace rt
