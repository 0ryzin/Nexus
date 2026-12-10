// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS "time:u" / "time:a" / "time:s": clocks and time zones. Written from switchbrew's Glue
// services page (command tables; SystemClockContext, SteadyClockTimePoint, CalendarTime,
// CalendarAdditionalInfo layouts) and cross-checked with libnx's time.c. Original NEXUS code.
//
// The device is located in "UTC" (NEXUS's configured time zone: the console's time zone database
// is firmware data NEXUS does not ship). The user/local/network system clocks follow the host's
// UTC clock; the steady clock counts the emulated system ticks since boot.
//
// IStaticService: 0-4 Get*Clock / GetTimeZoneService, 100 IsStandardUserSystemClockAutomaticCorrectionEnabled.
//   20 GetSharedMemoryNativeHandle is a reported gap (its layout is not publicly documented).
// ISystemClock: 0 GetCurrentTime, 2 GetSystemClockContext (setting the clocks is a gap).
// ISteadyClock: 0 GetCurrentTimePoint.
// ITimeZoneService: 0 GetDeviceLocationName, 2 GetTotalLocationNameCount, 3 LoadLocationNameList,
//   4 LoadTimeZoneRule ("UTC" only), 100 ToCalendarTime, 101 ToCalendarTimeWithMyRule,
//   201 ToPosixTime, 202 ToPosixTimeWithMyRule.
#include <chrono>
#include <cstring>

#include "horizon/services.h"
#include "horizon/table_service.h"
#include "kernel/kernel.h"

namespace nexus::horizon {

namespace {
// NEXUS's steady-clock source id (a fixed UUID; the console generates one per RTC reset)
constexpr u8 kClockSource[16] = {0x4e, 0x45, 0x58, 0x55, 0x53, 0x2d, 0x53, 0x54, 0x45, 0x41, 0x44, 0x59, 0x00, 0x00, 0x00, 0x01};
// What LoadTimeZoneRule writes for "UTC": the rule buffer is opaque to the program (it only hands
// it back to ToCalendarTime/ToPosixTime), so NEXUS marks it with its own tag.
constexpr char kUtcRuleTag[] = "NEXUS-TZ-UTC";

i64 NowPosix() { return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }
i64 SteadySeconds(kernel::Kernel& k) { return static_cast<i64>(k.Ticks() / 19'200'000ull); } // 19.2 MHz system counter

// days since 1970-01-01 -> civil date (proleptic Gregorian), from the well-known era algorithm
void CivilFromDays(i64 z, i64& y, unsigned& m, unsigned& d) {
    z += 719468;
    const i64 era = (z >= 0 ? z : z - 146096) / 146097;
    const unsigned doe = static_cast<unsigned>(z - era * 146097);
    const unsigned yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    y = static_cast<i64>(yoe) + era * 400;
    const unsigned doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const unsigned mp = (5 * doy + 2) / 153;
    d = doy - (153 * mp + 2) / 5 + 1;
    m = mp < 10 ? mp + 3 : mp - 9;
    y += m <= 2;
}
i64 DaysFromCivil(i64 y, unsigned m, unsigned d) {
    y -= m <= 2;
    const i64 era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = static_cast<unsigned>(y - era * 400);
    const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<i64>(doe) - 719468;
}

// CalendarTime (8 bytes) + CalendarAdditionalInfo (0x18 bytes) for a UTC posix time
void ToCalendarUtc(CmifContext& c, i64 t) {
    i64 days = t / 86400, secs = t % 86400;
    if (secs < 0) { secs += 86400; --days; }
    i64 y;
    unsigned m, d;
    CivilFromDays(days, y, m, d);
    u8 cal[8] = {};
    const u16 year = static_cast<u16>(y);
    std::memcpy(cal, &year, 2);
    cal[2] = static_cast<u8>(m);
    cal[3] = static_cast<u8>(d);
    cal[4] = static_cast<u8>(secs / 3600);
    cal[5] = static_cast<u8>(secs / 60 % 60);
    cal[6] = static_cast<u8>(secs % 60);
    u8 info[0x18] = {};
    const u32 wday = static_cast<u32>(((days % 7) + 11) % 7); // 1970-01-01 was a Thursday (4)
    const u32 yday = static_cast<u32>(days - DaysFromCivil(y, 1, 1));
    std::memcpy(info, &wday, 4);
    std::memcpy(info + 4, &yday, 4);
    std::memcpy(info + 8, "UTC", 3);
    c.out.insert(c.out.end(), cal, cal + 8);
    c.out.insert(c.out.end(), info, info + sizeof info);
}

bool RuleIsUtc(CmifContext& c, unsigned index) {
    std::vector<u8> rule;
    if (!c.ReadInBuffer(index, rule, true) || rule.size() < sizeof kUtcRuleTag) return false;
    return !std::memcmp(rule.data(), kUtcRuleTag, sizeof kUtcRuleTag);
}

std::shared_ptr<kernel::ServiceObject> SystemClock() {
    auto s = std::make_shared<TableService>("time:ISystemClock");
    s->On(0, [](CmifContext& c) { c.Out<i64>(NowPosix()); return kReplied; });
    s->On(2, [](CmifContext& c) { // SystemClockContext: offset (posix at steady time 0), SteadyClockTimePoint
        const i64 steady = SteadySeconds(c.kernel);
        c.Out<i64>(NowPosix() - steady);
        c.Out<i64>(steady);
        c.out.insert(c.out.end(), kClockSource, kClockSource + 16);
        return kReplied;
    });
    return s;
}

std::shared_ptr<kernel::ServiceObject> SteadyClock() {
    auto s = std::make_shared<TableService>("time:ISteadyClock");
    s->On(0, [](CmifContext& c) {
        c.Out<i64>(SteadySeconds(c.kernel));
        c.out.insert(c.out.end(), kClockSource, kClockSource + 16);
        return kReplied;
    });
    return s;
}

std::shared_ptr<kernel::ServiceObject> TimeZone() {
    auto s = std::make_shared<TableService>("time:ITimeZoneService");
    auto name = [](CmifContext& c) { u8 n[0x24] = {}; std::memcpy(n, "UTC", 3); c.out.insert(c.out.end(), n, n + sizeof n); return kReplied; };
    s->On(0, name);
    s->On(2, Returns<i32>(1));
    s->On(3, [](CmifContext& c) { // LoadLocationNameList(s32 index) -> s32 count + B buffer of 0x24-byte names
        i32 index = 0;
        c.In(0, index);
        u8 n[0x24] = {};
        std::memcpy(n, "UTC", 3);
        size_t w = 0;
        const bool give = index == 0 && c.WriteOutBuffer(0, n, sizeof n, &w) && w == sizeof n;
        c.Out<i32>(give ? 1 : 0);
        return kReplied;
    });
    s->On(4, [](CmifContext& c) { // LoadTimeZoneRule(LocationName 0x24) + B buffer (0x4000-byte rule)
        if (c.in.size() < 0x24) return c.Gap("LoadTimeZoneRule: input");
        const std::string loc(reinterpret_cast<const char*>(c.in.data()), strnlen(reinterpret_cast<const char*>(c.in.data()), 0x24));
        if (loc != "UTC") return c.Gap("LoadTimeZoneRule(\"" + loc + "\"): only UTC is available (the time zone database is firmware data)");
        std::vector<u8> rule(0x4000, 0);
        std::memcpy(rule.data(), kUtcRuleTag, sizeof kUtcRuleTag);
        size_t w = 0;
        if (!c.WriteOutBuffer(0, rule.data(), rule.size(), &w)) return c.Gap("LoadTimeZoneRule: no output buffer");
        return kReplied;
    });
    s->On(100, [](CmifContext& c) { // ToCalendarTime(PosixTime) + A buffer (rule)
        i64 t = 0;
        c.In(0, t);
        if (!RuleIsUtc(c, 0)) return c.Gap("ToCalendarTime with a rule NEXUS did not load");
        ToCalendarUtc(c, t);
        return kReplied;
    });
    s->On(101, [](CmifContext& c) { i64 t = 0; c.In(0, t); ToCalendarUtc(c, t); return kReplied; });
    auto to_posix = [](CmifContext& c) { // (CalendarTime) -> s32 count + C/B buffer of PosixTime
        if (c.in.size() < 8) return c.Gap("ToPosixTime: input");
        u16 y;
        std::memcpy(&y, c.in.data(), 2);
        const unsigned mo = c.in[2], d = c.in[3], h = c.in[4], mi = c.in[5], se = c.in[6];
        const i64 t = DaysFromCivil(y, mo, d) * 86400 + h * 3600 + mi * 60 + se;
        size_t w = 0;
        if (!c.WriteOutBuffer(0, &t, 8, &w)) return c.Gap("ToPosixTime: no output buffer");
        c.Out<i32>(1);
        return kReplied;
    };
    s->On(201, [to_posix](CmifContext& c) {
        if (!RuleIsUtc(c, 0)) return c.Gap("ToPosixTime with a rule NEXUS did not load");
        return to_posix(c);
    });
    s->On(202, to_posix);
    return s;
}
} // namespace

std::shared_ptr<kernel::ServiceObject> MakeTime(const std::string& name) {
    auto s = std::make_shared<TableService>(name);
    s->On(0, Opens(SystemClock)).On(1, Opens(SystemClock)).On(2, Opens(SteadyClock)).On(3, Opens(TimeZone)).On(4, Opens(SystemClock));
    s->On(100, Returns<u8>(0));
    s->On(20, [](CmifContext& c) { return c.Gap("time GetSharedMemoryNativeHandle: the shared memory layout is not publicly documented; not implemented"); });
    return s;
}

} // namespace nexus::horizon
