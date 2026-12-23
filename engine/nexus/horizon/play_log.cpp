// SPDX-License-Identifier: GPL-3.0-or-later
// The play log and pdm:qry, which reads it. Command numbers and layouts: libnx (pdm.h, pdm.c, applet.c; ISC, read, not copied).
// Commands 18 and 19, which libnx does not have, are checked as interface facts against Lichii (GPL-3.0, commit ec988e1).
// Assumed: an application that was never played is left out of a list; a single query of one gives a record of zeros.
// The console's lists of single events (0, 8-12) are not kept: gaps. Original NEXUS code.
#include "horizon/play_log.h"

#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>

#include "horizon/services.h"
#include "horizon/table_service.h"
#include "kernel/kernel.h"

namespace nexus::horizon {
namespace {
std::filesystem::path P(const std::string& s) { return std::filesystem::path(std::u8string(s.begin(), s.end())); }
u32 Minutes(i64 posix) { return posix <= 946598400 ? 0 : static_cast<u32>((posix - 946598400) / 60); } // the log's own clock
} // namespace

void PlayLog::Open(const std::string& path) {
    std::lock_guard<std::mutex> l(m_);
    path_ = path;
    records_.clear();
    std::ifstream f(P(path));
    for (std::string line; std::getline(f, line);) {
        u64 app = 0, u0 = 0, u1 = 0;
        Record r;
        if (std::sscanf(line.c_str(), "%" SCNx64 " %" SCNx64 " %" SCNx64 " %" SCNu32 " %" SCNd64 " %" SCNd64 " %" SCNu64, &app, &u0, &u1, &r.launches, &r.first, &r.last, &r.ns) == 7)
            records_[{app, u0, u1}] = r;
    }
}
std::string PlayLog::Save() {
    std::lock_guard<std::mutex> l(m_);
    if (path_.empty()) return "";
    const std::filesystem::path to = P(path_);
    std::filesystem::path tmp = to;
    tmp += ".new";
    std::error_code ec;
    std::filesystem::create_directories(to.parent_path(), ec);
    {
        std::ofstream f(tmp, std::ios::trunc);
        for (const auto& [k, r] : records_) {
            char line[160];
            std::snprintf(line, sizeof line, "%016" PRIx64 " %016" PRIx64 " %016" PRIx64 " %" PRIu32 " %" PRId64 " %" PRId64 " %" PRIu64 "\n", std::get<0>(k), std::get<1>(k), std::get<2>(k), r.launches, r.first, r.last, r.ns);
            f << line;
        }
        f.flush();
        if (!f) return "the play log could not be written";
    }
    std::filesystem::rename(tmp, to, ec);
    return ec ? "the play log could not be put in place: " + ec.message() : "";
}
void PlayLog::Launched(u64 application, const u64 user[2], i64 now) {
    std::lock_guard<std::mutex> l(m_);
    Record& r = records_[{application, user[0], user[1]}];
    if (!r.launches++) r.first = now;
    r.last = now;
}
void PlayLog::Played(u64 application, const u64 user[2], u64 ns, i64 now) {
    std::lock_guard<std::mutex> l(m_);
    Record& r = records_[{application, user[0], user[1]}];
    r.ns += ns;
    r.last = now;
}
std::optional<PlayLog::Record> PlayLog::Find(u64 application, const u64* user) const {
    std::lock_guard<std::mutex> l(m_);
    std::optional<Record> all;
    for (auto it = records_.lower_bound({application, 0, 0}); it != records_.end() && std::get<0>(it->first) == application; ++it) {
        if (user && (std::get<1>(it->first) != user[0] || std::get<2>(it->first) != user[1])) continue;
        const Record& r = it->second;
        if (!all) { all = r; continue; }
        all->launches += r.launches;
        all->first = std::min(all->first, r.first);
        all->last = std::max(all->last, r.last);
        all->ns += r.ns;
    }
    return all;
}

namespace {
// The applications a list asks for, at most as many as the reply has room for.
bool Asked(CmifContext& c, size_t entry, std::vector<u64>& ids) {
    std::vector<u8> raw;
    if (!c.ReadInBuffer(0, raw, true)) return false;
    ids.resize(std::min<size_t>(raw.size() / 8, c.OutBufferSize(0) / entry));
    if (!ids.empty()) std::memcpy(ids.data(), raw.data(), ids.size() * 8);
    return true;
}
} // namespace

kernel::HandlerStatus AnswerPlayStatistics(CmifContext& c, const PlayLog* log, const u64* user) {
    std::vector<u64> ids, out;
    if (!Asked(c, 0x18, ids)) return c.Gap("play statistics without a list of applications");
    for (u64 id : ids)
        if (const auto r = log ? log->Find(id, user) : std::nullopt) out.insert(out.end(), {id, r->ns, r->launches});
    if (!out.empty() && !c.WriteOutBuffer(0, out.data(), out.size() * 8, nullptr)) return c.Gap("play statistics: buffer");
    c.Out<i32>(static_cast<i32>(out.size() / 3));
    return kReplied;
}

namespace {
std::shared_ptr<kernel::ServiceObject> MakePdmQuery(std::shared_ptr<HostConfig> cfg) {
    auto s = std::make_shared<TableService>("pdm:qry");
    // QueryPlayStatisticsByApplicationId(AndUserAccountId). Since 10.0.0 a flag comes first; since 16.0.0 the reply is longer.
    auto one = [cfg](bool by_user) {
        return [cfg, by_user](CmifContext& c) {
            const size_t at = cfg->system_version[0] >= 10 ? 8 : 0;
            u64 id = 0, user[2] = {};
            if (!c.In(at, id) || (by_user && !c.In(at + 8, user))) return c.Gap("QueryPlayStatistics: arguments");
            const PlayLog::Record r = (cfg->play_log ? cfg->play_log->Find(id, by_user ? user : nullptr) : std::nullopt).value_or(PlayLog::Record{});
            c.Out<u64>(id);
            if (cfg->system_version[0] >= 16) {
                for (i64 t : {r.first, r.last}) { c.Out<u64>(0); c.Out<i64>(t); c.Out<i64>(t); } // entry number, by the user's and the network's clock
                c.Out<u64>(r.ns);
                c.Out<u32>(r.launches);
                c.Out<u32>(0);
            } else {
                for (i64 t : {r.first, r.last}) { c.Out<u32>(0); c.Out<u32>(Minutes(t)); c.Out<u32>(Minutes(t)); }
                c.Out<u32>(static_cast<u32>(r.ns / 60'000'000'000));
                c.Out<u32>(r.launches);
            }
            return kReplied;
        };
    };
    s->On(4, one(false)).On(5, one(true));
    auto last = [cfg](CmifContext& c) { // QueryLastPlayTime
        std::vector<u64> ids;
        if (!Asked(c, 0x18, ids)) return c.Gap("QueryLastPlayTime without a list of applications");
        const i64 now = static_cast<i64>(std::time(nullptr));
        std::vector<u32> out;
        for (u64 id : ids)
            if (const auto r = cfg->play_log ? cfg->play_log->Find(id, nullptr) : std::nullopt)
                out.insert(out.end(), {static_cast<u32>(id), static_cast<u32>(id >> 32), Minutes(r->last), Minutes(r->last), static_cast<u32>(std::max<i64>(now - r->last, 0) / 60), 1u});
        if (!out.empty() && !c.WriteOutBuffer(0, out.data(), out.size() * 4, nullptr)) return c.Gap("QueryLastPlayTime: buffer");
        c.Out<i32>(static_cast<i32>(out.size() / 6));
        return kReplied;
    };
    s->On(7, last).On(17, last);
    s->On(18, [cfg](CmifContext& c) { return AnswerPlayStatistics(c, cfg->play_log.get(), nullptr); });
    s->On(19, [cfg](CmifContext& c) {
        u64 user[2] = {};
        if (!c.In(8, user)) return c.Gap("QueryApplicationPlayStatisticsByUserAccountIdForSystem: arguments");
        return AnswerPlayStatistics(c, cfg->play_log.get(), user);
    });
    return s;
}
} // namespace

void RegisterPlayLogServices(kernel::Kernel& k, std::shared_ptr<HostConfig> cfg) {
    k.RegisterService("pdm:qry", [cfg] { return MakePdmQuery(cfg); });
}

} // namespace nexus::horizon
