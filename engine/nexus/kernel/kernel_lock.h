// SPDX-License-Identifier: GPL-3.0-or-later
// The lock of the kernel, which every emulated core takes for each call of the kernel. It is held for a few microseconds at a
// time, so who finds it taken waits in place for a moment before it sleeps, and nobody makes a system call when nobody sleeps. Who holds it for
// what, and for how long others waited, is counted for the performance log. Original NEXUS code.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <string>
#include <thread>
#include <vector>

#include "common/types.h"

namespace nexus::kernel {

class KernelLock {
public:
    // What it is held for: 0 to 0xFF, the call of the kernel with this number; the others by themselves.
    enum For : u32 { Choosing = 0x100, Host, Posts, Timers, Other, kFor };
    void Lock(u32 what = Other);
    void Unlock();
    void Now(u32 what); // by who holds it: from here on it is for this
    struct Use { u64 times = 0, ns = 0, worst_ns = 0; };
    std::string Text(const char* (*name)(u32)) const; // the longest holders
    u64 waited_ns() const { return waited_.load(std::memory_order_relaxed); }

private:
    using clock = std::chrono::steady_clock;
    void Wait();
    void WakeOne();
    void Count(clock::time_point now);
    std::atomic<u32> state_{0}; // 0 free, 1 taken, 2 taken and somebody sleeps
    std::atomic<u64> waited_{0}, waits_{0};
    // by the holder
    clock::time_point since_{};
    u32 what_ = Other;
    std::array<Use, kFor> uses_{};
};

} // namespace nexus::kernel
