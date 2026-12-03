// set / set:sys - system settings (language, region, firmware version, settings items).
#include "../ipc.hpp"
#include "../runtime.hpp"

namespace rt {
namespace {

uint64_t lang(const char* s) {
    uint64_t v = 0;
    std::memcpy(&v, s, std::min<size_t>(std::strlen(s), 8));
    return v;
}
const std::vector<uint64_t>& languages() {
    static std::vector<uint64_t> l = [] {
        std::vector<uint64_t> v;
        for (const char* s : {"ja", "en-US", "fr", "de", "it", "es", "zh-CN", "ko", "nl", "pt", "ru", "zh-TW", "en-GB",
                              "fr-CA", "es-419", "zh-Hans", "zh-Hant", "pt-BR"})
            v.push_back(lang(s));
        return v;
    }();
    return l;
}

class SettingsServer : public ServiceObject {
public:
    SettingsServer() : ServiceObject("set") {
        on(0, "GetLanguageCode", [](IpcCtx& c) { c.push<uint64_t>(lang("en-US")); });
        auto list = [](size_t max) {
            return [max](IpcCtx& c) {
                size_t n = std::min(max, languages().size());
                c.write_out(0, languages().data(), n * 8);
                c.push<int32_t>((int32_t)n);
            };
        };
        on(1, "GetAvailableLanguageCodes", list(15));
        on(3, "GetAvailableLanguageCodeCount", [](IpcCtx& c) { c.push<int32_t>(15); });
        on(4, "GetRegionCode", [](IpcCtx& c) { c.push<int32_t>(2); });  // Europe
        on(5, "GetAvailableLanguageCodes2", list(64));
        on(6, "GetAvailableLanguageCodeCount2", [](IpcCtx& c) { c.push<int32_t>((int32_t)languages().size()); });
        on(8, "GetQuestFlag", [](IpcCtx& c) { c.push<uint8_t>(0); });
    }
};

class SystemSettingsServer : public ServiceObject {
public:
    SystemSettingsServer() : ServiceObject("set:sys") {
        auto fw = [](IpcCtx& c) {
            uint8_t v[0x100] = {};
            v[0] = 13; v[1] = 2; v[2] = 0;  // 13.2.0 (matches the SDK this game was built with)
            std::strcpy((char*)v + 0x08, "NX");
            std::strcpy((char*)v + 0x28, "13.2.0");
            std::strcpy((char*)v + 0x68, "NintendoSDK Firmware for NX 13.2.0");
            c.write_out(0, v, sizeof v);
        };
        on(3, "GetFirmwareVersion", fw);
        on(4, "GetFirmwareVersion2", fw);
        on(23, "GetColorSetId", [](IpcCtx& c) { c.push<int32_t>(0); });
        on(37, "GetSettingsItemValueSize", [](IpcCtx& c) { c.push<uint64_t>(0); });
        on(38, "GetSettingsItemValue", [](IpcCtx& c) {
            auto name = c.read_in(0), key = c.read_in(1);
            log("[set:sys] GetSettingsItemValue(%s, %s) -> 0", (const char*)name.data(), (const char*)key.data());
            c.push<uint64_t>(0);
        });
        on(60, "IsUserSystemClockAutomaticCorrectionEnabled", [](IpcCtx& c) { c.push<uint8_t>(0); });
        on(62, "GetDebugModeFlag", [](IpcCtx& c) { c.push<uint8_t>(0); });
        on(77, "GetDeviceNickName", [](IpcCtx& c) {
            char name[0x80] = "b3port";
            c.write_out(0, name, sizeof name);
        });
        on(90, "GetMiiAuthorId", [](IpcCtx& c) {
            c.push<uint64_t>(0x1234);
            c.push<uint64_t>(0x5678);
        });
    }
};

const bool registered = [] {
    register_service("set", [] { return std::make_shared<SettingsServer>(); });
    register_service("set:sys", [] { return std::make_shared<SystemSettingsServer>(); });
    return true;
}();

}  // namespace
}  // namespace rt
