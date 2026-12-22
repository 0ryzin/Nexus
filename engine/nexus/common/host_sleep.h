// SPDX-License-Identifier: GPL-3.0-or-later
// A host thread's sleep that another thread can end, precise enough for a guest's short sleeps. On Windows
// condition variables wait in steps of the system timer (up to 15.6 ms), so a high-resolution waitable timer is
// used there (Windows 10 1803; before that an ordinary one, with the timer period asked down to 1 ms).
// Original NEXUS code.
#pragma once
#include "common/types.h"

#ifdef _WIN32
namespace nexus {
class HostSleeper {
public:
    HostSleeper();
    ~HostSleeper();
    HostSleeper(const HostSleeper&) = delete;
    HostSleeper& operator=(const HostSleeper&) = delete;
    void Reset();       // forgets an earlier Wake
    void Wake();        // from any thread: ends this sleep, or the next one before a Reset
    void Sleep(u64 ns); // until then, or Wake

private:
    void *event_ = nullptr, *timer_ = nullptr;
};
// While it exists, the system timer has its finest period.
class HostTimerPeriod {
public:
    HostTimerPeriod();
    ~HostTimerPeriod();
};
} // namespace nexus
#else
#include <chrono>
#include <condition_variable>
#include <mutex>
namespace nexus {
class HostSleeper {
public:
    void Reset() { std::lock_guard<std::mutex> g(m_); woken_ = false; }
    void Wake() {
        { std::lock_guard<std::mutex> g(m_); woken_ = true; }
        wake_.notify_one();
    }
    void Sleep(u64 ns) {
        std::unique_lock<std::mutex> l(m_);
        wake_.wait_for(l, std::chrono::nanoseconds(ns), [this] { return woken_; });
    }

private:
    std::mutex m_;
    std::condition_variable wake_;
    bool woken_ = false;
};
class HostTimerPeriod { public: HostTimerPeriod() {} };
} // namespace nexus
#endif
