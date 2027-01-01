// SPDX-License-Identifier: GPL-3.0-or-later
// Where one of the engine's threads spends its time: another thread looks at it a hundred times a second, notes where in the
// engine it is, and the performance log gets a list. On Windows only (elsewhere there are tools for it, and nothing is listed).
// The list has places in the engine and names of modules, nothing of the game. Original NEXUS code.
#pragma once

#include <atomic>
#include <memory>
#include <string>

namespace nexus {

class ThreadSampler {
public:
    explicit ThreadSampler(std::string thread); // a NamedThread's name; it may come later
    ~ThreadSampler();
    ThreadSampler(const ThreadSampler&) = delete;
    ThreadSampler& operator=(const ThreadSampler&) = delete;
    // The places it was in most: by itself (or in something it called outside of the engine), and with all that it called.
    // `heavy`: only while `heavy_now` was set (pictures with much to draw: menus and loading say little about those).
    // `Slow`: only while no picture had come for kSlowMs (what a game does while it stands still: loading, a battle's start).
    enum class Of { Last, Heavy, Slow };
    std::string List(unsigned most, Of of = Of::Last) const;
    static inline std::atomic<bool> heavy_now{false};
    static constexpr long long kSlowMs = 150;
    static inline std::atomic<long long> picture_at{0}; // when the last picture came, in ms of the steady clock; 0: none yet

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace nexus
