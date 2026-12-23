// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS: time zones. A zone is read from a TZif file (RFC 8536: versions 1 to 3, with the POSIX
// string for the times after its last change), as the console's time zone archive
// (010000000000080E) and most systems have them. Original NEXUS code.
#pragma once

#include <span>
#include <string>
#include <vector>

#include "common/types.h"

namespace nexus::horizon {

struct CalendarTime { i64 year = 1970; u32 month = 1, day = 1, hour = 0, minute = 0, second = 0; };
struct CalendarInfo { u32 weekday = 4, yearday = 0; std::string zone = "UTC"; bool dst = false; i32 offset = 0; }; // weekday 0: Sunday

i64 DaysFromCivil(i64 year, u32 month, u32 day); // since 1 January 1970
CalendarTime CivilFromSeconds(i64 seconds);      // of a clock that shows UTC

class TimeZone {
public:
    struct Type { i32 offset = 0; bool dst = false; std::string name = "UTC"; };
    TimeZone() = default; // UTC
    // "" when the file could be read, or what is wrong with it.
    std::string Load(std::span<const u8> tzif);
    const Type& At(i64 utc) const;
    void ToCalendar(i64 utc, CalendarTime& t, CalendarInfo& info) const;
    // The times at which clocks in the zone show `t`: none (skipped by a change), one, or two, the earlier first.
    std::vector<i64> ToUtc(const CalendarTime& t) const;

private:
    struct Rule { u8 kind = 0; u32 month = 0, week = 0, day = 0; i32 time = 7200; }; // kind: 'M', 'J' or 0 (n)
    bool ParsePosix(const std::string& s);
    static i64 When(const Rule& r, i64 year); // seconds from the start of the year, on the zone's own clock
    std::vector<i64> at_;
    std::vector<u8> index_;
    std::vector<Type> types_{Type{}};
    size_t first_ = 0;           // the type before the first change
    bool has_rule_ = false, has_dst_ = false;
    Type standard_, daylight_;
    Rule begin_, end_;
};

// The computer's own zone: its name ("Europe/London"), "" when the system does not tell.
std::string HostTimeZoneName();
// A zone's TZif file from the system's own database, empty when it has none (Windows).
std::vector<u8> HostTimeZoneFile(const std::string& name);

} // namespace nexus::horizon
