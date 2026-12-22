// SPDX-License-Identifier: GPL-3.0-or-later
#include "common/host_sleep.h"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <timeapi.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

namespace nexus {
HostSleeper::HostSleeper() {
    event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    timer_ = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (!timer_) timer_ = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
}
HostSleeper::~HostSleeper() {
    if (event_) CloseHandle(event_);
    if (timer_) CloseHandle(timer_);
}
void HostSleeper::Reset() { ResetEvent(event_); }
void HostSleeper::Wake() { SetEvent(event_); }
void HostSleeper::Sleep(u64 ns) {
    LARGE_INTEGER due;
    due.QuadPart = -static_cast<LONGLONG>(ns / 100 + 1); // relative, in units of 100 ns
    const HANDLE both[2] = {event_, timer_};
    if (timer_ && SetWaitableTimer(timer_, &due, 0, nullptr, nullptr, FALSE)) WaitForMultipleObjects(2, both, FALSE, INFINITE);
    else WaitForSingleObject(event_, static_cast<DWORD>(ns / 1'000'000 + 1));
}
HostTimerPeriod::HostTimerPeriod() { timeBeginPeriod(1); }
HostTimerPeriod::~HostTimerPeriod() { timeEndPeriod(1); }
} // namespace nexus
#endif
