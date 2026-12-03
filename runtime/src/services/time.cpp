// time:u / time:a / time:s - clocks and time zones (UTC for now).
//
// Steady clock: seconds since boot (from the 19.2 MHz system tick), fixed source id.
// System clocks: context offset = Unix time at boot, so time = offset + steady seconds.
// The same contexts are published in the time shared memory, which the SDK reads directly.
#include <chrono>
#include <ctime>

#include "../ipc.hpp"
#include "../runtime.hpp"

extern "C" uint64_t rt_cntpct(CPU* c);

namespace rt {
namespace {

struct Uuid {
    uint64_t lo = 0x6233746F70726F74ull, hi = 0x6170707274696D65ull;  // fixed clock source id
};
struct SteadyClockTimePoint {
    int64_t time_point;
    Uuid source;
};
struct SystemClockContext {
    int64_t offset;
    SteadyClockTimePoint steady;
};
struct CalendarTime {
    int16_t year;
    int8_t month, day, hour, minute, second, pad;
};
struct CalendarAdditionalInfo {
    uint32_t day_of_week, day_of_year;
    char tz_name[8];
    uint32_t is_dst;
    int32_t utc_offset;
};

int64_t steady_seconds() { return (int64_t)(rt_cntpct(nullptr) / 19200000ull); }
int64_t boot_unix() {
    static const int64_t t = (int64_t)std::time(nullptr) - steady_seconds();
    return t;
}
SystemClockContext clock_context() { return {boot_unix(), {0, Uuid{}}}; }

std::shared_ptr<KSharedMemory> time_shm() {
    static std::shared_ptr<KSharedMemory> shm = [] {
        auto s = std::make_shared<KSharedMemory>(0x1000);
        // LockFreeAtomicType<T> { u32 counter; T value[2]; } at the documented offsets
        struct SteadyCtx { uint64_t internal_offset; Uuid source; } steady{0, Uuid{}};
        s->put<uint32_t>(0x00, 0);
        s->put(0x08, steady);
        s->put(0x08 + sizeof steady, steady);
        SystemClockContext sys = clock_context();
        for (size_t base : {0x38, 0x80}) {  // local and network system clock contexts
            s->put<uint32_t>(base, 0);
            s->put(base + 8, sys);
            s->put(base + 8 + sizeof sys, sys);
        }
        s->put<uint32_t>(0xC8, 0);  // automatic correction: disabled
        return s;
    }();
    return shm;
}

// Proleptic Gregorian conversion (days from 1970-01-01).
void to_calendar(int64_t t, CalendarTime& ct, CalendarAdditionalInfo& info) {
    int64_t days = t >= 0 ? t / 86400 : (t - 86399) / 86400, secs = t - days * 86400;
    int64_t z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;
    int64_t doe = z - era * 146097, yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t y = yoe + era * 400, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int64_t d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) y++;
    ct = {(int16_t)y, (int8_t)m, (int8_t)d, (int8_t)(secs / 3600), (int8_t)(secs / 60 % 60), (int8_t)(secs % 60), 0};
    std::memset(&info, 0, sizeof info);
    info.day_of_week = (uint32_t)((days % 7 + 11) % 7);  // 1970-01-01 was a Thursday (4)
    bool leap = (y % 4 == 0 && y % 100 != 0) || y % 400 == 0;
    static const int cum[12] = {0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334};
    info.day_of_year = (uint32_t)(cum[m - 1] + d - 1 + (leap && m > 2 ? 1 : 0));
    std::memcpy(info.tz_name, "UTC", 3);
}
int64_t from_calendar(const CalendarTime& ct) {
    int64_t y = ct.year, m = ct.month, d = ct.day;
    y -= m <= 2;
    int64_t era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400;
    int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (era * 146097 + doe - 719468) * 86400 + ct.hour * 3600 + ct.minute * 60 + ct.second;
}

class SystemClock : public ServiceObject {
public:
    SystemClock() : ServiceObject("time:ISystemClock") {
        on(0, "GetCurrentTime", [](IpcCtx& c) { c.push<int64_t>(boot_unix() + steady_seconds()); });
        stub(1, "SetCurrentTime");
        on(2, "GetSystemClockContext", [](IpcCtx& c) { c.push(clock_context()); });
        stub(3, "SetSystemClockContext");
        on(4, "GetOperationEventReadableHandle", [](IpcCtx& c) { c.copy_out.push_back(kernel().new_handle(std::make_shared<KEvent>())); });
    }
};

class SteadyClock : public ServiceObject {
public:
    SteadyClock() : ServiceObject("time:ISteadyClock") {
        on(0, "GetCurrentTimePoint", [](IpcCtx& c) { c.push(SteadyClockTimePoint{steady_seconds(), Uuid{}}); });
        on(2, "GetTestOffset", [](IpcCtx& c) { c.push<int64_t>(0); });
        on(100, "GetRtcValue", [](IpcCtx& c) { c.push<int64_t>(boot_unix() + steady_seconds()); });
        on(101, "IsRtcResetDetected", [](IpcCtx& c) { c.push<uint8_t>(0); });
        on(102, "GetSetupResultValue", [](IpcCtx& c) { c.push<uint32_t>(0); });
        on(200, "GetInternalOffset", [](IpcCtx& c) { c.push<int64_t>(0); });
    }
};

class TimeZoneService : public ServiceObject {
public:
    TimeZoneService() : ServiceObject("time:ITimeZoneService") {
        on(0, "GetDeviceLocationName", [](IpcCtx& c) {
            char name[0x24] = "UTC";
            for (char ch : name) c.push<char>(ch);
        });
        stub(1, "SetDeviceLocationName");
        on(2, "GetTotalLocationNameCount", [](IpcCtx& c) { c.push<uint32_t>(1); });
        on(3, "LoadLocationNameList", [](IpcCtx& c) {
            char name[0x24] = "UTC";
            c.write_out(0, name, sizeof name);
            c.push<uint32_t>(1);
        });
        on(4, "LoadTimeZoneRule", [](IpcCtx& c) {
            std::vector<uint8_t> rule(0x4000, 0);  // empty rule: treated as UTC by these handlers
            c.write_out(0, rule.data(), rule.size());
        });
        on(5, "GetTimeZoneRuleVersion", [](IpcCtx& c) {
            char v[0x10] = "2024a";
            for (char ch : v) c.push<char>(ch);
        });
        auto to_cal = [](IpcCtx& c) {
            CalendarTime ct;
            CalendarAdditionalInfo info;
            to_calendar(c.pop<int64_t>(), ct, info);
            c.push(ct);
            c.push(info);
        };
        on(100, "ToCalendarTime", to_cal);
        on(101, "ToCalendarTimeWithMyRule", to_cal);
        auto to_posix = [](IpcCtx& c) {
            CalendarTime ct = c.pop<CalendarTime>();
            int64_t t = from_calendar(ct);
            c.write_out(0, &t, sizeof t);
            c.push<uint32_t>(1);
        };
        on(201, "ToPosixTime", to_posix);
        on(202, "ToPosixTimeWithMyRule", to_posix);
    }
};

class StaticService : public ServiceObject {
public:
    explicit StaticService(const char* n) : ServiceObject(n) {
        for (uint32_t id : {0u, 1u, 4u, 5u})
            on(id, "GetSystemClock", [](IpcCtx& c) { c.push_object(std::make_shared<SystemClock>()); });
        on(2, "GetStandardSteadyClock", [](IpcCtx& c) { c.push_object(std::make_shared<SteadyClock>()); });
        on(3, "GetTimeZoneService", [](IpcCtx& c) { c.push_object(std::make_shared<TimeZoneService>()); });
        on(20, "GetSharedMemoryNativeHandle", [](IpcCtx& c) { c.copy_out.push_back(kernel().new_handle(time_shm())); });
        on(100, "IsStandardUserSystemClockAutomaticCorrectionEnabled", [](IpcCtx& c) { c.push<uint8_t>(0); });
        stub(101, "SetStandardUserSystemClockAutomaticCorrectionEnabled");
        on(200, "IsStandardNetworkSystemClockAccuracySufficient", [](IpcCtx& c) { c.push<uint8_t>(1); });
        on(300, "CalculateMonotonicSystemClockBaseTimePoint", [](IpcCtx& c) { c.push<int64_t>(boot_unix()); });
        on(500, "CalculateStandardUserSystemClockDifferenceByUser", [](IpcCtx& c) { c.push<int64_t>(0); });
        on(501, "CalculateSpanBetween", [](IpcCtx& c) { c.push<int64_t>(0); });
    }
};

const bool registered = [] {
    for (const char* n : {"time:u", "time:a", "time:s"})
        register_service(n, [n] { return std::make_shared<StaticService>(n); });
    return true;
}();

}  // namespace
}  // namespace rt
