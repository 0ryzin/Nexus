// SPDX-FileCopyrightText: 2026 NEXUS Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <chrono>
#include <deque>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace nexus::abi {

// What a session asked the system for, kept in memory and written when it ends to
// independent/reports/<title id>.trail.txt: names of services and commands with their results, where modules were
// loaded, and where every thread was. A game that stops says why only through this. Nothing of the game's own data.
class Trail {
public:
    void Clear();
    void Add(std::string_view line); // from any thread
    // The lines that are kept for the whole session (loading, threads, failures), then the last ones of all.
    std::string Text(std::string_view head, const std::vector<std::string>& threads) const;
    static constexpr size_t kPinned = 5000, kLast = 4000;

private:
    struct Line { double ms; std::string text; unsigned times = 1; };
    static void Put(std::string& out, const Line& l);
    mutable std::mutex m_;
    std::vector<Line> pinned_;
    std::deque<Line> last_;
    std::set<std::string> seen_;
    std::chrono::steady_clock::time_point start_ = std::chrono::steady_clock::now();
};

} // namespace nexus::abi
