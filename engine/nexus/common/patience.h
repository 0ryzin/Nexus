// SPDX-License-Identifier: GPL-3.0-or-later
// How long the game may be kept waiting for what is made for the first time (a program, a pipeline), spread over time: a short
// wait now and then is not seen, many in a row are a game that stops. Original NEXUS code.
#pragma once

#include <algorithm>
#include <chrono>

namespace nexus {

class Patience {
public:
    using clock = std::chrono::steady_clock;
    using ns = std::chrono::nanoseconds;
    ns most = std::chrono::milliseconds(24); // in one go
    int share = 12;                          // and over time, one part of so many
    ns Left() {
        const auto now = clock::now();
        left_ = std::min(most, last_ == clock::time_point{} ? most : left_ + std::chrono::duration_cast<ns>(now - last_) / share);
        last_ = now;
        return std::max(left_, ns{0});
    }
    void Spend(ns n) { left_ -= n; }

private:
    ns left_{0};
    clock::time_point last_{};
};

} // namespace nexus
