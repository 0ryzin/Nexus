// SPDX-License-Identifier: GPL-3.0-or-later
#include "horizon/time_zone.h"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>

namespace nexus::horizon {

i64 DaysFromCivil(i64 y, u32 m, u32 d) { // proleptic Gregorian, by eras of 400 years
    y -= m <= 2;
    const i64 era = (y >= 0 ? y : y - 399) / 400;
    const u32 yoe = static_cast<u32>(y - era * 400);
    const u32 doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
    const u32 doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + static_cast<i64>(doe) - 719468;
}
CalendarTime CivilFromSeconds(i64 s) {
    i64 days = s / 86400, secs = s % 86400;
    if (secs < 0) { secs += 86400; --days; }
    i64 z = days + 719468;
    const i64 era = (z >= 0 ? z : z - 146096) / 146097;
    const u32 doe = static_cast<u32>(z - era * 146097);
    const u32 yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const u32 doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const u32 mp = (5 * doy + 2) / 153;
    CalendarTime t;
    t.day = doy - (153 * mp + 2) / 5 + 1;
    t.month = mp < 10 ? mp + 3 : mp - 9;
    t.year = static_cast<i64>(yoe) + era * 400 + (t.month <= 2);
    t.hour = static_cast<u32>(secs / 3600);
    t.minute = static_cast<u32>(secs / 60 % 60);
    t.second = static_cast<u32>(secs % 60);
    return t;
}

namespace {
bool Leap(i64 y) { return (y % 4 == 0 && y % 100 != 0) || y % 400 == 0; }
u64 Big(const u8* p, u32 n) { u64 v = 0; for (u32 k = 0; k < n; ++k) v = v << 8 | p[k]; return v; }

// A POSIX TZ string's parts, from `s` on.
struct Text {
    const std::string& s;
    size_t at = 0;
    bool End() const { return at >= s.size(); }
    bool Skip(char c) { if (End() || s[at] != c) return false; ++at; return true; }
    bool Name(std::string& out) {
        const size_t from = at;
        if (Skip('<')) {
            while (!End() && s[at] != '>') ++at;
            out = s.substr(from + 1, at - from - 1);
            return Skip('>') && !out.empty();
        }
        while (!End() && ((s[at] | 0x20) >= 'a' && (s[at] | 0x20) <= 'z')) ++at;
        out = s.substr(from, at - from);
        return out.size() >= 3;
    }
    bool Number(u32& v, u32 most) {
        const size_t from = at;
        v = 0;
        while (!End() && s[at] >= '0' && s[at] <= '9' && at - from < 4) v = v * 10 + static_cast<u32>(s[at++] - '0');
        return at != from && v <= most;
    }
    bool Time(i32& seconds) { // [+-]hh[:mm[:ss]]
        const bool minus = Skip('-');
        if (!minus) Skip('+');
        u32 h, m = 0, sec = 0;
        if (!Number(h, 167)) return false;
        if (Skip(':')) {
            if (!Number(m, 59)) return false;
            if (Skip(':') && !Number(sec, 59)) return false;
        }
        seconds = static_cast<i32>(h * 3600 + m * 60 + sec) * (minus ? -1 : 1);
        return true;
    }
};
} // namespace

i64 TimeZone::When(const Rule& r, i64 year) {
    const i64 start = DaysFromCivil(year, 1, 1);
    i64 day;
    if (r.kind == 'M') { // day `day` of week `week` of the month, 5 the last one
        const i64 first = DaysFromCivil(year, r.month, 1);
        const i64 weekday = ((first % 7) + 11) % 7;
        day = first + (r.day + 7 - weekday) % 7 + 7 * (static_cast<i64>(r.week) - 1);
        const i64 next = r.month == 12 ? DaysFromCivil(year + 1, 1, 1) : DaysFromCivil(year, r.month + 1, 1);
        if (day >= next) day -= 7;
    } else if (r.kind == 'J') day = start + r.day - 1 + (Leap(year) && r.day >= 60); // 1 to 365, 29 February not counted
    else day = start + r.day;                                                        // 0 to 365
    return (day - start) * 86400 + r.time;
}

bool TimeZone::ParsePosix(const std::string& s) {
    Text t{s};
    i32 off = 0;
    if (!t.Name(standard_.name) || !t.Time(off)) return false;
    standard_.offset = -off; // (POSIX counts west)
    standard_.dst = false;
    has_dst_ = false;
    if (t.End()) return true;
    if (!t.Name(daylight_.name)) return false;
    daylight_.dst = true;
    daylight_.offset = standard_.offset + 3600;
    if (!t.End() && t.s[t.at] != ',') { if (!t.Time(off)) return false; daylight_.offset = -off; }
    for (Rule* r : {&begin_, &end_}) {
        if (!t.Skip(',')) return false;
        *r = Rule{};
        if (t.Skip('M')) {
            r->kind = 'M';
            if (!t.Number(r->month, 12) || !r->month || !t.Skip('.') || !t.Number(r->week, 5) || !r->week || !t.Skip('.') || !t.Number(r->day, 6)) return false;
        } else {
            if (t.Skip('J')) r->kind = 'J';
            if (!t.Number(r->day, 365)) return false;
        }
        if (t.Skip('/') && !t.Time(r->time)) return false;
    }
    return has_dst_ = t.End();
}

std::string TimeZone::Load(std::span<const u8> d) {
    struct Counts { u32 utc, std, leap, time, type, chars; };
    size_t at = 0;
    u32 size = 4;
    Counts n{};
    const auto header = [&]() -> std::string {
        if (d.size() - at < 44 || std::memcmp(&d[at], "TZif", 4)) return "not a TZif file";
        u32* c = &n.utc;
        for (u32 k = 0; k < 6; ++k) c[k] = static_cast<u32>(Big(&d[at + 20 + 4 * k], 4));
        const u64 bytes = u64{n.time} * (size + 1) + u64{n.type} * 6 + n.chars + u64{n.leap} * (size + 4) + n.std + n.utc;
        if (!n.type || n.type > 256 || n.time > 100000 || bytes > d.size() - at - 44) return "a TZif file that ends early";
        return {};
    };
    if (std::string e = header(); !e.empty()) return e;
    const u8 version = d[4];
    if (version >= '2') { // the same again with 64-bit times
        at += 44 + size_t{n.time} * 5 + size_t{n.type} * 6 + n.chars + size_t{n.leap} * 8 + n.std + n.utc;
        size = 8;
        if (std::string e = header(); !e.empty()) return e;
    }
    const u8* p = &d[at + 44];
    std::vector<i64> times(n.time);
    for (u32 k = 0; k < n.time; ++k, p += size) times[k] = size == 8 ? static_cast<i64>(Big(p, 8)) : static_cast<i32>(Big(p, 4));
    std::vector<u8> index(p, p + n.time);
    p += n.time;
    const char* chars = reinterpret_cast<const char*>(p + size_t{n.type} * 6);
    std::vector<Type> types(n.type);
    for (Type& t : types) {
        t.offset = static_cast<i32>(Big(p, 4));
        t.dst = p[4] != 0;
        if (p[5] >= n.chars || std::abs(t.offset) > 26 * 3600) return "a TZif file with a wrong local time";
        t.name.assign(chars + p[5], strnlen(chars + p[5], n.chars - p[5]));
        p += 6;
    }
    for (u32 k = 0; k < n.time; ++k) if (index[k] >= n.type || (k && times[k] <= times[k - 1])) return "a TZif file with wrong changes";
    at_ = std::move(times);
    index_ = std::move(index);
    types_ = std::move(types);
    first_ = 0;
    for (size_t k = 0; k < types_.size(); ++k) if (!types_[k].dst) { first_ = k; break; }
    has_rule_ = false;
    if (size == 8) {
        const u8* foot = p + n.chars + size_t{n.leap} * 12 + n.std + n.utc;
        const u8* const end = d.data() + d.size();
        if (foot < end && *foot == '\n') {
            const u8* stop = std::find(foot + 1, end, '\n');
            has_rule_ = ParsePosix(std::string(foot + 1, stop));
        }
    }
    return {};
}

const TimeZone::Type& TimeZone::At(i64 utc) const {
    if (has_rule_ && (at_.empty() || utc >= at_.back())) {
        if (!has_dst_) return standard_;
        const i64 year = CivilFromSeconds(utc + standard_.offset).year, start = DaysFromCivil(year, 1, 1) * 86400;
        const i64 on = start + When(begin_, year) - standard_.offset, off = start + When(end_, year) - daylight_.offset;
        const bool summer = on < off ? utc >= on && utc < off : utc >= on || utc < off; // (south of the equator it goes over the new year)
        return summer ? daylight_ : standard_;
    }
    const auto it = std::upper_bound(at_.begin(), at_.end(), utc);
    return it == at_.begin() ? types_[first_] : types_[index_[static_cast<size_t>(it - at_.begin()) - 1]];
}
void TimeZone::ToCalendar(i64 utc, CalendarTime& t, CalendarInfo& info) const {
    const Type& z = At(utc);
    t = CivilFromSeconds(utc + z.offset);
    const i64 days = DaysFromCivil(t.year, t.month, t.day);
    info.weekday = static_cast<u32>(((days % 7) + 11) % 7); // 1 January 1970 was a Thursday
    info.yearday = static_cast<u32>(days - DaysFromCivil(t.year, 1, 1));
    info.zone = z.name;
    info.dst = z.dst;
    info.offset = z.offset;
}
std::vector<i64> TimeZone::ToUtc(const CalendarTime& t) const {
    const i64 local = DaysFromCivil(t.year, t.month, t.day) * 86400 + t.hour * 3600 + t.minute * 60 + t.second;
    std::vector<i64> out;
    for (const i64 near : {local - 86400, local + 86400}) { // the offsets before and after a change close to it
        const i64 utc = local - At(near).offset;
        if (At(utc).offset == At(near).offset && std::find(out.begin(), out.end(), utc) == out.end()) out.push_back(utc);
    }
    std::sort(out.begin(), out.end());
    return out;
}

std::string HostTimeZoneName() {
#ifdef _MSC_VER
    try { return std::string(std::chrono::current_zone()->name()); } catch (...) { return {}; }
#else
    const auto after = [](const std::string& path) {
        const size_t k = path.find("zoneinfo/");
        return k == std::string::npos ? std::string() : path.substr(k + 9);
    };
    if (const char* tz = std::getenv("TZ"); tz && *tz) {
        const std::string s = *tz == ':' ? tz + 1 : tz;
        return s[0] == '/' ? after(s) : s;
    }
    std::error_code ec;
    if (std::string s = after(std::filesystem::read_symlink("/etc/localtime", ec).string()); !s.empty()) return s;
    std::ifstream f("/etc/timezone");
    std::string s;
    std::getline(f, s);
    return s;
#endif
}
std::vector<u8> HostTimeZoneFile(const std::string& name) {
#ifndef _WIN32
    if (name.empty() || name.find("..") != std::string::npos || name[0] == '/') return {};
    std::ifstream f("/usr/share/zoneinfo/" + name, std::ios::binary);
    if (f) return std::vector<u8>(std::istreambuf_iterator<char>(f), {});
#else
    (void)name;
#endif
    return {};
}

} // namespace nexus::horizon
