// SPDX-FileCopyrightText: 2026 NEXUS Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include "abi/trail.h"

#include <cstdio>

namespace nexus::abi {

void Trail::Clear() {
    std::lock_guard<std::mutex> g(m_);
    pinned_.clear();
    last_.clear();
    seen_.clear();
    start_ = std::chrono::steady_clock::now();
}

void Trail::Add(std::string_view s) {
    if (s.size() > 1600) s = s.substr(0, 1600);
    std::lock_guard<std::mutex> g(m_);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start_).count();
    if (!last_.empty() && last_.back().text == s) { ++last_.back().times; return; }
    const size_t arrow = s.rfind(" -> 0x");
    const bool failed = arrow != std::string_view::npos && s.substr(arrow) != " -> 0x0";
    const bool first = s.rfind("ipc:", 0) == 0 && seen_.size() < 1000 && seen_.insert(std::string(s)).second; // (each kind of request once)
    const bool pause = s.rfind("pause:", 0) == 0; // (few, and what the log is read for)
    if ((failed || first || s.rfind("ipc:", 0) != 0) && (pinned_.size() < kPinned || (pause && pinned_.size() < 2 * kPinned))) pinned_.push_back({ms, std::string(s)});
    last_.push_back({ms, std::string(s)});
    if (last_.size() > kLast) last_.pop_front();
}

void Trail::Put(std::string& out, const Line& l) {
    char at[32];
    std::snprintf(at, sizeof at, "%10.1f  ", l.ms);
    out += at;
    for (char c : l.text) out += c == '\n' || c == '\r' ? ' ' : c;
    if (l.times > 1) out += "  (" + std::to_string(l.times) + " times)";
    out += '\n';
}

std::string Trail::Text(std::string_view head, const std::vector<std::string>& threads) const {
    std::lock_guard<std::mutex> g(m_);
    std::string out(head);
    out += "\n\n-- threads at the end\n";
    for (const std::string& t : threads) out += t + '\n';
    out += "\n-- loading, threads, failures and what is missing (ms from the start)\n";
    for (const Line& l : pinned_) Put(out, l);
    out += "\n-- the last requests\n";
    for (const Line& l : last_) Put(out, l);
    return out;
}

} // namespace nexus::abi
