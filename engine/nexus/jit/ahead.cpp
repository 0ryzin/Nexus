// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: the game's code translated before it is needed. Original NEXUS code.
#include "jit/ahead.h"

#include <algorithm>
#include <unordered_set>

#include "common/named_thread.h"

namespace nexus::jit {

CodeAhead::CodeAhead(SharedCode& code, GuestMemory& mem, const JitOptions& opt, std::vector<u64> keys, unsigned threads) : code_(code), mem_(mem), opt_(opt), keys_(std::move(keys)) {
    at_.reserve(keys_.size());
    for (u32 k = 0; k < keys_.size(); ++k) at_.emplace(keys_[k], k);
    asked_.assign(keys_.size() / kPiece + 1, 0);
    if (keys_.empty()) return;
    for (unsigned k = 0; k < threads; ++k) threads_.emplace_back([this] { Main(); });
}
CodeAhead::~CodeAhead() {
    { std::lock_guard<std::mutex> l(m_); stop_ = true; }
    any_.notify_all();
    for (std::thread& t : threads_) t.join();
}

void CodeAhead::Near(u64 key) {
    const auto it = at_.find(key);
    if (it == at_.end()) return;
    const u32 from = it->second / kPiece, to = std::min<u32>(from + kWindow, static_cast<u32>(asked_.size()));
    bool some = false;
    {
        std::lock_guard<std::mutex> l(m_);
        for (u32 k = to; k-- > from;) { // (what comes first is taken first)
            if (asked_[k]) continue;
            asked_[k] = 1;
            todo_.push_back(k);
            some = true;
        }
    }
    if (some) any_.notify_all();
}

void CodeAhead::Main() {
    AfterTheGame();
    Jit maker(mem_, opt_);
    maker.Share(code_);
    std::unique_lock<std::mutex> l(m_);
    for (;;) {
        any_.wait(l, [&] { return stop_ || !todo_.empty(); });
        if (stop_) return;
        const u32 piece = todo_.back();
        todo_.pop_back();
        l.unlock();
        u64 n = 0;
        const size_t end = std::min<size_t>((size_t{piece} + 1) * kPiece, keys_.size());
        for (size_t k = size_t{piece} * kPiece; k < end; ++k) n += maker.Prepare(keys_[k]);
        made_.fetch_add(n, std::memory_order_relaxed);
        l.lock();
    }
}

std::vector<u64> CodeAhead::Merge(const std::vector<u64>& before, const std::vector<u64>& now, size_t most) {
    std::vector<u64> out;
    std::unordered_set<u64> there;
    out.reserve(std::min(most, now.size() + before.size()));
    there.reserve(out.capacity());
    for (const auto* list : {&before, &now})
        for (u64 k : *list) if (out.size() < most && there.insert(k).second) out.push_back(k);
    return out;
}

} // namespace nexus::jit
