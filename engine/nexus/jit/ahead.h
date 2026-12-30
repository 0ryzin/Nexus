// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: the game's code translated before it is needed. Original NEXUS code.
//
// A place that a game comes to for the first time (its menu, a battle) runs tens of thousands of blocks that nobody has
// translated, one after the other: a second in which there is no picture. Which blocks an earlier run came to, and in which
// order, is kept in a file; when this run comes to one of them, a few threads translate those that followed it then.
#pragma once
#include <condition_variable>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "jit/jit.h"

namespace nexus::jit {

class CodeAhead {
public:
    CodeAhead(SharedCode& code, GuestMemory& mem, const JitOptions& opt, std::vector<u64> keys, unsigned threads);
    ~CodeAhead();
    CodeAhead(const CodeAhead&) = delete;
    CodeAhead& operator=(const CodeAhead&) = delete;
    void Near(u64 key); // the program is there now (any thread; costs nothing where all is done)
    // Earlier runs' blocks in their order, then what this one used besides, in the order of its first use.
    static std::vector<u64> Merge(const std::vector<u64>& before, const std::vector<u64>& now, size_t most);
    const std::vector<u64>& keys() const { return keys_; }
    u64 made() const { return made_.load(std::memory_order_relaxed); }

private:
    static constexpr u32 kPiece = 256, kWindow = 24; // blocks that a thread takes at a time; pieces ahead
    void Main();
    SharedCode& code_;
    GuestMemory& mem_;
    const JitOptions opt_;
    std::vector<u64> keys_;
    std::unordered_map<u64, u32> at_; // read only after the start
    std::mutex m_;
    std::condition_variable any_;
    std::vector<u32> todo_;  // pieces, the next one last
    std::vector<u8> asked_;  // of each piece
    std::atomic<u64> made_{0};
    bool stop_ = false;
    std::vector<std::thread> threads_;
};

} // namespace nexus::jit
