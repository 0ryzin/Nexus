// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS "time:u" / "time:a" / "time:s": clocks and time zones. Written from switchbrew's Glue
// services page (command tables; SystemClockContext, SteadyClockTimePoint, CalendarTime,
// CalendarAdditionalInfo layouts) and cross-checked with libnx's time.c. Original NEXUS code.
//
// The device is where the computer is (HostConfig::time_zone, else the system's own zone). A zone's file comes from
// the user's firmware (its time zone archive) or from the system's database; without either, the computer's own zone
// is not known beyond its present offset, and other zones are not found. The user, local and network clocks follow the
// host's clock. The steady clock runs on from one start of NEXUS to the next, as the console's does: games save its
// time points and compare them later.
//
// The shared memory (IStaticService 20), which games read the clocks from: five objects, each {u32 counter; u32; T
// value[2]}, of which value[counter & 1] is current. 0x00 steady clock {s64 nanoseconds at tick 0; source id}, 0x38
// local and 0x80 network SystemClockContext (libnx's time.c); 0xC8 automatic correction (bool) and 0xD0 continuous
// adjustment (0x38 bytes) as Lichii's shared_memory.h describes them (interface facts only).
#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <optional>

#include "horizon/services.h"
#include "horizon/table_service.h"
#include "horizon/time_zone.h"
#include "fs/romfs.h"
#include "kernel/event.h"
#include "kernel/kernel.h"

namespace nexus::horizon {

namespace {
// NEXUS's steady-clock source id (a fixed UUID; the console generates one per RTC reset)
constexpr u8 kClockSource[16] = {0x4e, 0x45, 0x58, 0x55, 0x53, 0x2d, 0x53, 0x54, 0x45, 0x41, 0x44, 0x59, 0x00, 0x00, 0x00, 0x01};
constexpr i64 kSteadyZero = 1'483'228'800; // the steady clock's 0: 1 January 2017
constexpr u64 kZoneArchive = 0x010000000000080Eull;
constexpr kernel::Result kPermissionDenied{116, 1}, kNotInitialized{116, 103}, kNotFound{116, 200}, kZoneNotFound{116, 989};

i64 NowPosix() { return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count(); }

template <typename T> void Put(std::vector<u8>& out, const T& v) { const u8* p = reinterpret_cast<const u8*>(&v); out.insert(out.end(), p, p + sizeof v); }
void PutName(std::vector<u8>& out, const std::string& s, size_t n) { std::vector<u8> b(n); std::memcpy(b.data(), s.data(), std::min(s.size(), n - 1)); out.insert(out.end(), b.begin(), b.end()); }
template <typename T> bool Get(const std::vector<u8>& in, size_t at, T& v) { if (at + sizeof v > in.size()) return false; std::memcpy(&v, &in[at], sizeof v); return true; }

struct SteadyPoint { i64 seconds = 0; u8 source[16] = {}; };
struct ClockContext { i64 offset = 0; SteadyPoint at; }; // SystemClockContext
static_assert(sizeof(ClockContext) == 0x20);

struct Clocks {
    std::shared_ptr<HostConfig> cfg;
    i64 base_ns = 0;     // the steady clock at tick 0
    i64 offset = 0;      // posix time - steady time
    std::shared_ptr<kernel::SharedMemory> shm = std::make_shared<kernel::SharedMemory>();
    std::map<std::string, std::optional<TimeZone>> zones; // read so far
    std::string home;    // the device's zone
    bool archive_open = false;
    fs::RomFs archive;

    static i64 Nanoseconds(u64 ticks) { return static_cast<i64>(ticks / 12 * 625 + ticks % 12 * 625 / 12); } // 19.2 MHz
    void Start(kernel::Kernel& k) {
        if (shm->block) return;
        const i64 now = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
        base_ns = now - kSteadyZero * 1'000'000'000 - Nanoseconds(k.Ticks());
        offset = kSteadyZero;
        shm->block = std::make_shared<mem::MemoryBlock>(0x1000);
        shm->user_perm = mem::PermR;
        SteadyPoint steady{base_ns, {}};
        std::memcpy(steady.source, kClockSource, 16);
        const ClockContext c = Context();
        struct Adjustment { i64 rtc_offset = 0, scale = 0, shift = 0, lower = 0, upper = 0; u8 source[16]; } adjust; // none: lower is the base time
        adjust.lower = adjust.upper = base_ns;
        std::memcpy(adjust.source, kClockSource, 16);
        const auto object = [this](size_t at, const void* v, size_t n) { for (size_t copy = 0; copy < 2; ++copy) std::memcpy(shm->block->data() + at + 8 + copy * n, v, n); };
        const u8 automatic = 0;
        object(0x00, &steady, sizeof steady);
        object(0x38, &c, sizeof c);
        object(0x80, &c, sizeof c);
        object(0xC8, &automatic, 1);
        object(0xD0, &adjust, sizeof adjust);
    }
    SteadyPoint Steady(kernel::Kernel& k) {
        Start(k);
        SteadyPoint p{(base_ns + Nanoseconds(k.Ticks())) / 1'000'000'000, {}};
        std::memcpy(p.source, kClockSource, 16);
        return p;
    }
    ClockContext Context() const {
        ClockContext c;
        c.offset = offset;
        c.at.seconds = base_ns / 1'000'000'000;
        std::memcpy(c.at.source, kClockSource, 16);
        return c;
    }
    i64 Now(kernel::Kernel& k) { return Steady(k).seconds + offset; }

    // ---- zones ----
    bool Archive() {
        if (!archive_open) {
            archive_open = true;
            const auto s = cfg->data_content ? cfg->data_content(kZoneArchive) : nullptr;
            if (s && !archive.Open(s).empty()) archive = {};
        }
        return archive.file_count() != 0;
    }
    std::vector<u8> ArchiveFile(const std::string& path) {
        fs::RomFs::File f;
        if (!Archive() || !archive.FindFile(path, f) || f.size > (1u << 20)) return {};
        std::vector<u8> b(f.size);
        const auto s = archive.OpenFile(f);
        if (!s || !s->Read(0, b.data(), b.size())) return {};
        return b;
    }
    const TimeZone* Zone(const std::string& name) {
        auto it = zones.find(name);
        if (it == zones.end()) {
            std::optional<TimeZone> z;
            std::vector<u8> file = ArchiveFile("/zoneinfo/" + name);
            if (file.empty()) file = HostTimeZoneFile(name);
            TimeZone read;
            if (!file.empty() && read.Load(file).empty()) z = std::move(read);
            else if (name == "UTC") z = TimeZone();
            it = zones.emplace(name, std::move(z)).first;
        }
        return it->second ? &*it->second : nullptr;
    }
    const std::string& Home() {
        if (home.empty()) {
            home = cfg->time_zone.empty() ? HostTimeZoneName() : cfg->time_zone;
            if (home.empty() || home.size() > 0x23 || !Zone(home)) home = "UTC"; // (nothing better is known)
        }
        return home;
    }
    std::vector<std::string> Names() {
        std::vector<std::string> v;
        std::string line;
        for (const u8 b : ArchiveFile("/binaryList.txt")) {
            if (b == '\n' || b == '\r') { if (!line.empty()) v.push_back(line); line.clear(); }
            else line += static_cast<char>(b);
        }
        if (!line.empty()) v.push_back(line);
        if (v.empty()) { v.push_back(Home()); if (Home() != "UTC") v.push_back("UTC"); }
        return v;
    }
};

// CalendarTime (8 bytes) and CalendarAdditionalInfo (0x18)
void Calendar(const TimeZone& z, i64 t, std::vector<u8>& time, std::vector<u8>& more) {
    CalendarTime c;
    CalendarInfo i;
    z.ToCalendar(t, c, i);
    Put(time, static_cast<u16>(c.year));
    for (const u32 v : {c.month, c.day, c.hour, c.minute, c.second, 0u}) time.push_back(static_cast<u8>(v));
    Put(more, i.weekday);
    Put(more, i.yearday);
    PutName(more, i.zone, 8);
    Put(more, u32{i.dst});
    Put(more, i.offset);
}

std::shared_ptr<kernel::ServiceObject> SystemClock(std::shared_ptr<Clocks> st, bool ephemeral) {
    auto s = std::make_shared<TableService>("time:ISystemClock");
    if (ephemeral) { // the network's time for this session: only a console that went online has it
        for (u32 cmd : {0u, 2u}) s->On(cmd, [](CmifContext& c) { c.result = kNotInitialized; return kReplied; });
        return s;
    }
    s->On(0, [st](CmifContext& c) { c.Out<i64>(st->Now(c.kernel)); return kReplied; });
    s->On(2, [st](CmifContext& c) { st->Start(c.kernel); c.Out(st->Context()); return kReplied; });
    for (u32 cmd : {1u, 3u}) s->On(cmd, [](CmifContext& c) { c.result = kPermissionDenied; return kReplied; }); // setting it is for the system's own programs
    s->On(4, GivesEvent(std::make_shared<kernel::ReadableEvent>())); // GetOperationEventReadableHandle
    return s;
}

std::shared_ptr<kernel::ServiceObject> SteadyClock(std::shared_ptr<Clocks> st) {
    auto s = std::make_shared<TableService>("time:ISteadyClock");
    s->On(0, [st](CmifContext& c) { c.Out(st->Steady(c.kernel)); return kReplied; });
    for (u32 cmd : {2u, 200u}) s->On(cmd, Returns<i64>(0)); // GetTestOffset, GetInternalOffset
    s->On(100, [](CmifContext& c) { c.Out<i64>(NowPosix()); return kReplied; }); // GetRtcValue
    s->On(101, Returns<u8>(0));                             // IsRtcResetDetected
    s->On(102, Returns<u32>(0));                            // GetSetupResultValue
    return s;
}

// LoadTimeZoneRule's buffer is only handed back to these commands: NEXUS keeps the zone's name in it.
constexpr char kRuleTag[] = "NEXUS time zone";
const TimeZone* ZoneOfRule(Clocks& st, CmifContext& c) {
    std::vector<u8> rule;
    if (!c.ReadInBuffer(0, rule, true) || rule.size() < sizeof kRuleTag + 0x24 || std::memcmp(rule.data(), kRuleTag, sizeof kRuleTag)) return nullptr;
    const char* name = reinterpret_cast<const char*>(&rule[sizeof kRuleTag]);
    return st.Zone(std::string(name, strnlen(name, 0x24)));
}

std::shared_ptr<kernel::ServiceObject> TimeZoneService(std::shared_ptr<Clocks> st) {
    auto s = std::make_shared<TableService>("time:ITimeZoneService");
    s->On(0, [st](CmifContext& c) { PutName(c.out, st->Home(), 0x24); return kReplied; });
    s->On(1, [](CmifContext& c) { c.result = kPermissionDenied; return kReplied; }); // SetDeviceLocationName
    s->On(2, [st](CmifContext& c) { c.Out<i32>(static_cast<i32>(st->Names().size())); return kReplied; });
    s->On(3, [st](CmifContext& c) { // LoadLocationNameList(s32 index) -> s32 count + B buffer of 0x24-byte names
        i32 index = 0;
        c.In(0, index);
        const auto names = st->Names();
        const size_t room = c.OutBufferSize(0) / 0x24;
        std::vector<u8> b;
        i32 n = 0;
        for (size_t k = static_cast<size_t>(std::max(index, 0)); k < names.size() && static_cast<size_t>(n) < room; ++k, ++n) PutName(b, names[k], 0x24);
        size_t w = 0;
        if (n && !c.WriteOutBuffer(0, b.data(), b.size(), &w)) return c.Gap("LoadLocationNameList: no output buffer");
        c.Out<i32>(n);
        return kReplied;
    });
    s->On(4, [st](CmifContext& c) { // LoadTimeZoneRule(LocationName 0x24) + B buffer (0x4000-byte rule)
        if (c.in.size() < 0x24) return c.Gap("LoadTimeZoneRule: input");
        const std::string name(reinterpret_cast<const char*>(c.in.data()), strnlen(reinterpret_cast<const char*>(c.in.data()), 0x24));
        if (!st->Zone(name)) { c.kernel.Trace("time: no zone " + name); c.result = kZoneNotFound; return kReplied; }
        std::vector<u8> rule(0x4000, 0);
        std::memcpy(rule.data(), kRuleTag, sizeof kRuleTag);
        std::memcpy(&rule[sizeof kRuleTag], name.data(), name.size());
        size_t w = 0;
        if (!c.WriteOutBuffer(0, rule.data(), rule.size(), &w)) return c.Gap("LoadTimeZoneRule: no output buffer");
        return kReplied;
    });
    s->On(5, [](CmifContext& c) { PutName(c.out, "NEXUS", 0x10); return kReplied; }); // GetTimeZoneRuleVersion
    auto calendar = [st](CmifContext& c, const TimeZone* z) {
        i64 t = 0;
        c.In(0, t);
        std::vector<u8> more;
        Calendar(*z, t, c.out, more);
        c.out.insert(c.out.end(), more.begin(), more.end());
        return kReplied;
    };
    s->On(100, [st, calendar](CmifContext& c) { // ToCalendarTime(PosixTime) + A buffer (rule)
        const TimeZone* z = ZoneOfRule(*st, c);
        return z ? calendar(c, z) : c.Gap("ToCalendarTime with a rule NEXUS did not load");
    });
    s->On(101, [st, calendar](CmifContext& c) { return calendar(c, st->Zone(st->Home())); });
    auto to_posix = [](CmifContext& c, const TimeZone* z) { // (CalendarTime) -> s32 count + C buffer of PosixTime
        if (c.in.size() < 8) return c.Gap("ToPosixTime: input");
        CalendarTime t;
        u16 year;
        std::memcpy(&year, c.in.data(), 2);
        t.year = year;
        t.month = std::clamp<u32>(c.in[2], 1, 12);
        t.day = c.in[3]; t.hour = c.in[4]; t.minute = c.in[5]; t.second = c.in[6];
        std::vector<i64> all = z->ToUtc(t);
        all.resize(std::min(all.size(), static_cast<size_t>(c.OutBufferSize(0) / 8)));
        if (all.empty()) { c.result = kNotFound; return kReplied; } // a time that a change of the clocks skips
        size_t w = 0;
        if (!c.WriteOutBuffer(0, all.data(), all.size() * 8, &w)) return c.Gap("ToPosixTime: no output buffer");
        c.Out<i32>(static_cast<i32>(all.size()));
        return kReplied;
    };
    s->On(201, [st, to_posix](CmifContext& c) {
        const TimeZone* z = ZoneOfRule(*st, c);
        return z ? to_posix(c, z) : c.Gap("ToPosixTime with a rule NEXUS did not load");
    });
    s->On(202, [st, to_posix](CmifContext& c) { return to_posix(c, st->Zone(st->Home())); });
    return s;
}

// ClockSnapshot (0xD0 bytes, switchbrew): both clocks' contexts, times and calendars, the steady clock, the zone's
// name, whether the user's clock is corrected by the network's, and the initial type.
constexpr size_t kSnapshot = 0xD0;
HandlerStatus Snapshot(Clocks& st, CmifContext& c, u8 type, const ClockContext& user, const ClockContext& network) {
    const SteadyPoint steady = st.Steady(c.kernel);
    const auto time = [&](const ClockContext& x) { return std::memcmp(x.at.source, steady.source, 16) ? i64{0} : x.offset + steady.seconds; };
    const TimeZone& z = *st.Zone(st.Home());
    std::vector<u8> b, calendars, more;
    Put(b, user);
    Put(b, network);
    Put(b, time(user));
    Put(b, time(network));
    Calendar(z, time(user), calendars, more);
    Calendar(z, time(network), calendars, more);
    b.insert(b.end(), calendars.begin(), calendars.end());
    b.insert(b.end(), more.begin(), more.end());
    Put(b, steady);
    PutName(b, st.Home(), 0x24);
    b.push_back(0);
    b.push_back(type);
    b.resize(kSnapshot);
    size_t w = 0;
    if (!c.WriteOutBuffer(0, b.data(), b.size(), &w) || w != kSnapshot) return c.Gap("GetClockSnapshot: no output buffer");
    return kReplied;
}
} // namespace

std::function<std::shared_ptr<kernel::ServiceObject>(const std::string&)> MakeTimeServices(std::shared_ptr<HostConfig> cfg) {
    auto st = std::make_shared<Clocks>();
    st->cfg = std::move(cfg);
    return [st](const std::string& name) -> std::shared_ptr<kernel::ServiceObject> {
        auto s = std::make_shared<TableService>(name);
        for (u32 cmd : {0u, 1u, 4u}) s->On(cmd, Opens([st] { return SystemClock(st, false); })); // user, network, local
        s->On(2, Opens([st] { return SteadyClock(st); }));
        s->On(3, Opens([st] { return TimeZoneService(st); }));
        s->On(5, Opens([st] { return SystemClock(st, true); }));
        s->On(20, [st](CmifContext& c) { st->Start(c.kernel); c.out_copy.push_back(st->shm); return kReplied; }); // GetSharedMemoryNativeHandle
        for (u32 cmd : {50u, 101u}) s->On(cmd, [](CmifContext& c) { c.result = kPermissionDenied; return kReplied; });
        s->On(51, [](CmifContext& c) { c.Out<i64>(NowPosix()); return kReplied; }); // GetStandardSteadyClockRtcValue
        s->On(100, Returns<u8>(0));      // IsStandardUserSystemClockAutomaticCorrectionEnabled
        s->On(102, Returns<i32>(2019));  // GetStandardUserSystemClockInitialYear
        s->On(200, Returns<u8>(1));      // IsStandardNetworkSystemClockAccuracySufficient: the computer keeps its clock right
        s->On(201, [st](CmifContext& c) { st->Start(c.kernel); c.Out(st->Context().at); return kReplied; });
        s->On(300, [st](CmifContext& c) { // CalculateMonotonicSystemClockBaseTimePoint: the clock's time at the last start of the console
            ClockContext x;
            c.In(0, x);
            const SteadyPoint now = st->Steady(c.kernel);
            if (std::memcmp(x.at.source, now.source, 16)) { c.result = kNotFound; return kReplied; }
            c.Out<i64>(x.offset + now.seconds - Clocks::Nanoseconds(c.kernel.Ticks()) / 1'000'000'000);
            return kReplied;
        });
        s->On(400, [st](CmifContext& c) { u8 type = 0; c.In(0, type); st->Start(c.kernel); return Snapshot(*st, c, type, st->Context(), st->Context()); });
        s->On(401, [st](CmifContext& c) { // (type, user context, network context)
            u8 type = 0;
            ClockContext user, network;
            c.In(0, type); c.In(8, user); c.In(8 + sizeof user, network);
            return Snapshot(*st, c, type, user, network);
        });
        const auto two = [](CmifContext& c, std::vector<u8>& a, std::vector<u8>& b) { return c.ReadInBuffer(0, a) && c.ReadInBuffer(1, b) && a.size() >= kSnapshot && b.size() >= kSnapshot; };
        s->On(500, [two](CmifContext& c) { // CalculateStandardUserSystemClockDifferenceByUser: by how much the user moved the clock
            std::vector<u8> a, b;
            if (!two(c, a, b)) return c.Gap("ClockSnapshot buffers");
            ClockContext x, y;
            Get(a, 0, x); Get(b, 0, y);
            c.Out<i64>(std::memcmp(x.at.source, y.at.source, 16) ? 0 : (y.offset - x.offset) * 1'000'000'000);
            return kReplied;
        });
        s->On(501, [two](CmifContext& c) { // CalculateSpanBetween, by the steady clock or, across a reset of it, the network's
            std::vector<u8> a, b;
            if (!two(c, a, b)) return c.Gap("ClockSnapshot buffers");
            SteadyPoint x, y;
            Get(a, 0x90, x); Get(b, 0x90, y);
            i64 span = y.seconds - x.seconds;
            if (std::memcmp(x.source, y.source, 16)) {
                i64 m = 0, n = 0;
                Get(a, 0x48, m); Get(b, 0x48, n);
                if (!m || !n) { c.result = kNotFound; return kReplied; }
                span = n - m;
            }
            c.Out<i64>(span * 1'000'000'000);
            return kReplied;
        });
        return s;
    };
}

} // namespace nexus::horizon
