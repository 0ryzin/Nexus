// SPDX-License-Identifier: GPL-3.0-or-later
// Time zones (horizon/time_zone.h) against the C library's, with the same files: random times over 180 years, and
// local times back to UTC, around changes of the clocks too. And files that are damaged.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <random>

#include "horizon/time_zone.h"

using namespace nexus;
using namespace nexus::horizon;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

int main() {
    std::mt19937_64 rng(5);
    CalendarTime t;
    CalendarInfo i;
    TimeZone utc;
    utc.ToCalendar(951782400 + 3723, t, i);
    CHECK(t.year == 2000 && t.month == 2 && t.day == 29 && t.hour == 1 && t.minute == 2 && t.second == 3 && i.weekday == 2 && i.yearday == 59 && i.zone == "UTC", "UTC without a file");
    // a file made here: New Zealand's rule, no changes, so that a system without a database tests something
    std::vector<u8> made;
    for (int version = 0; version < 2; ++version) {
        for (char c : {'T', 'Z', 'i', 'f', '2'}) made.push_back(static_cast<u8>(c));
        made.insert(made.end(), 15 + 4 * 4 + 3, 0);
        made.push_back(1);                                       // one type
        made.insert(made.end(), {0, 0, 0, 5});                   // five characters of names
        made.insert(made.end(), {0, 0, 0xA8, 0xC0, 0, 0, 'N', 'Z', 'S', 'T', 0});
    }
    for (const char c : std::string("\nNZST-12NZDT,M9.5.0,M4.1.0/3\n")) made.push_back(static_cast<u8>(c));
    TimeZone nz;
    const std::string made_error = nz.Load(made);
    nz.ToCalendar(1783252800, t, i); // 2026-07-05 12:00 UTC: winter there
    CHECK(made_error.empty() && t.day == 6 && t.hour == 0 && i.zone == "NZST" && !i.dst, "New Zealand in July (%s) %u %u %s", made_error.c_str(), t.day, t.hour, i.zone.c_str());
    nz.ToCalendar(1767268800, t, i); // 2026-01-01 12:00 UTC: summer
    CHECK(t.day == 2 && t.hour == 1 && i.zone == "NZDT" && i.dst && i.offset == 46800, "New Zealand in January");

    int zones = 0;
#ifndef _WIN32
    for (const char* name : {"Europe/London", "Europe/Dublin", "America/New_York", "Asia/Kolkata", "Australia/Lord_Howe", "America/Sao_Paulo", "Pacific/Kiritimati", "Africa/Casablanca",
                             "Australia/Sydney", "Asia/Tokyo", "America/St_Johns", "Asia/Tehran", "Pacific/Apia", "America/Nuuk", "Etc/UTC", "Antarctica/Troll"}) {
        const std::vector<u8> file = HostTimeZoneFile(name);
        if (file.empty()) continue;
        ++zones;
        TimeZone z;
        const std::string e = z.Load(file);
        CHECK(e.empty(), "%s: %s", name, e.c_str());
        setenv("TZ", name, 1);
        tzset();
        int bad = 0, lost = 0;
        for (int k = 0; k < 20000; ++k) {
            const time_t at = static_cast<time_t>(rng() % 5'680'281'600ull) - 1'577'923'200; // 1920 to 2099
            tm want{};
            localtime_r(&at, &want);
            z.ToCalendar(at, t, i);
            const bool same = t.year == want.tm_year + 1900 && t.month == static_cast<u32>(want.tm_mon + 1) && t.day == static_cast<u32>(want.tm_mday) && t.hour == static_cast<u32>(want.tm_hour) &&
                              t.minute == static_cast<u32>(want.tm_min) && t.second == static_cast<u32>(want.tm_sec) && i.weekday == static_cast<u32>(want.tm_wday) &&
                              i.yearday == static_cast<u32>(want.tm_yday) && i.dst == (want.tm_isdst > 0) && i.offset == want.tm_gmtoff && i.zone == want.tm_zone;
            if (!same && !bad++) std::printf("%s at %lld: %lld-%u-%u %u:%u %s, not %d-%d-%d %d:%d %s\n", name, static_cast<long long>(at), static_cast<long long>(t.year), t.month, t.day, t.hour, t.minute, i.zone.c_str(),
                                             want.tm_year + 1900, want.tm_mon + 1, want.tm_mday, want.tm_hour, want.tm_min, want.tm_zone);
            const auto back = z.ToUtc(t);
            lost += std::find(back.begin(), back.end(), at) == back.end();
        }
        CHECK(bad == 0, "%s: %d of 20000 times differ from the C library", name, bad);
        CHECK(lost == 0, "%s: %d local times do not come back", name, lost);
    }
    if (zones) {
        TimeZone z;
        z.Load(HostTimeZoneFile("Europe/London"));
        CHECK(z.ToUtc({2026, 3, 29, 1, 30, 0}).empty() && z.ToUtc({2026, 10, 25, 1, 30, 0}).size() == 2 && z.ToUtc({2026, 6, 1, 1, 30, 0}).size() == 1, "an hour that is skipped, one that comes twice");
        const std::vector<u8> good = HostTimeZoneFile("America/New_York");
        for (int k = 0; k < 20000; ++k) { // damaged: refused, or read without going wrong
            std::vector<u8> b = good;
            for (u64 n = rng() % 4; n < 4; ++n) b[rng() % b.size()] = static_cast<u8>(rng());
            if (rng() % 4 == 0) b.resize(rng() % b.size());
            TimeZone d;
            d.Load(b);
            d.ToCalendar(static_cast<i64>(rng() % 5'000'000'000ull), t, i);
            d.ToUtc(t);
        }
    }
#endif
    std::printf("time zones: %d checks, %d failures, %d zones of the system\n", checks, failures, zones);
    return failures != 0;
}
