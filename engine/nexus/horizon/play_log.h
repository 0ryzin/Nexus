// SPDX-License-Identifier: GPL-3.0-or-later
// What was played on this engine: for each application and user how often, how long, first and last. Games ask for it (am
// QueryApplicationPlayStatistics, pdm:qry). Kept in a text file of the engine's own. Original NEXUS code.
#pragma once
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <tuple>

#include "common/types.h"
#include "kernel/ipc.h"

namespace nexus::horizon {

class PlayLog {
public:
    struct Record {
        u32 launches = 0;
        i64 first = 0, last = 0; // seconds since 1970
        u64 ns = 0;              // played, without the time it was paused
    };
    // The file (UTF-8 path; none yet: an empty log). A line that cannot be read is left out.
    void Open(const std::string& path);
    std::string Save(); // "" or why not; writes a new file and puts it in place of the old one
    void Launched(u64 application, const u64 user[2], i64 now);
    void Played(u64 application, const u64 user[2], u64 ns, i64 now);
    // Of one user, or of all (user null). None when it was never played.
    std::optional<Record> Find(u64 application, const u64* user) const;

private:
    mutable std::mutex m_;
    std::string path_;
    std::map<std::tuple<u64, u64, u64>, Record> records_; // application, user
};

// The reply of am 110/111 and pdm:qry 18/19: buffer 0 out, PdmApplicationPlayStatistics (0x18) for each application of buffer 1
// that was played; -> s32 count.
kernel::HandlerStatus AnswerPlayStatistics(kernel::CmifContext& c, const PlayLog* log, const u64* user);

} // namespace nexus::horizon
