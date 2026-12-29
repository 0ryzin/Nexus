// SPDX-License-Identifier: GPL-3.0-or-later
#include "kernel/kernel_lock.h"

#include <cstdio>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace nexus::kernel {
namespace {
void Pause() {
#if defined(__x86_64__) || defined(_M_X64)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}
// (with fewer processors than that the holder may need this one)
bool Room() { static const bool room = std::thread::hardware_concurrency() >= 6; return room; }
u64 Ns(std::chrono::steady_clock::duration d) { return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(d).count()); }
#ifdef _WIN32
using WaitFn = BOOL(WINAPI*)(volatile VOID*, PVOID, SIZE_T, DWORD);
using WakeFn = VOID(WINAPI*)(PVOID);
struct Api {
    WaitFn wait = nullptr;
    WakeFn wake = nullptr;
    Api() {
        const HMODULE m = GetModuleHandleW(L"kernelbase.dll");
        if (!m) return;
        wait = reinterpret_cast<WaitFn>(reinterpret_cast<void*>(GetProcAddress(m, "WaitOnAddress")));
        wake = reinterpret_cast<WakeFn>(reinterpret_cast<void*>(GetProcAddress(m, "WakeByAddressSingle")));
        if (!wake) wait = nullptr;
    }
};
const Api& Of() { static const Api a; return a; }
#endif
} // namespace

void KernelLock::Wait() {
#ifdef _WIN32
    u32 taken = 2;
    if (const Api& a = Of(); a.wait) a.wait(&state_, &taken, 4, INFINITE); else Sleep(0);
#else
    state_.wait(2, std::memory_order_relaxed);
#endif
}
void KernelLock::WakeOne() {
#ifdef _WIN32
    if (const Api& a = Of(); a.wake) a.wake(&state_);
#else
    state_.notify_one();
#endif
}

void KernelLock::Lock(u32 what) {
    u32 free = 0;
    if (!state_.compare_exchange_strong(free, 1, std::memory_order_acquire, std::memory_order_relaxed)) {
        const auto from = clock::now();
        bool mine = false;
        for (int k = Room() ? 300 : 0; k && !mine; --k) {
            Pause();
            free = 0;
            mine = state_.load(std::memory_order_relaxed) == 0 && state_.compare_exchange_weak(free, 1, std::memory_order_acquire, std::memory_order_relaxed);
        }
        if (!mine) while (state_.exchange(2, std::memory_order_acquire) != 0) Wait();
        since_ = clock::now();
        waited_.fetch_add(Ns(since_ - from), std::memory_order_relaxed);
        waits_.fetch_add(1, std::memory_order_relaxed);
    } else since_ = clock::now();
    what_ = what;
}
void KernelLock::Count(clock::time_point now) {
    const u64 ns = Ns(now - since_);
    Use& u = uses_[what_ < kFor ? what_ : u32{Other}];
    ++u.times;
    u.ns += ns;
    u.worst_ns = std::max(u.worst_ns, ns);
}
void KernelLock::Now(u32 what) {
    const auto now = clock::now();
    Count(now);
    since_ = now;
    what_ = what;
}
void KernelLock::Unlock() {
    Count(clock::now());
    if (state_.exchange(0, std::memory_order_release) == 2) WakeOne();
}

std::string KernelLock::Text(const char* (*name)(u32)) const {
    std::vector<std::pair<Use, u32>> all; // (read without the lock: the numbers are for people)
    u64 ns = 0;
    for (u32 k = 0; k < kFor; ++k) if (uses_[k].times) { all.push_back({uses_[k], k}); ns += uses_[k].ns; }
    std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.first.ns > b.first.ns; });
    char b[200];
    std::snprintf(b, sizeof b, "the kernel's lock: held for %.0f ms in all, waited for %.0f ms (%llu times); held longest for", static_cast<double>(ns) / 1e6, static_cast<double>(waited_.load()) / 1e6,
                  static_cast<unsigned long long>(waits_.load()));
    std::string s = b;
    static const char* const kNames[] = {"choosing a thread", "the window and the clock", "what other threads left", "timers", "the rest"};
    for (size_t k = 0; k < all.size() && k < 24; ++k) {
        const auto& [u, what] = all[k];
        std::snprintf(b, sizeof b, "\n    %.0f ms, %llu times, %.1f us each (the longest %.0f us): %s", static_cast<double>(u.ns) / 1e6, static_cast<unsigned long long>(u.times),
                      static_cast<double>(u.ns) / 1e3 / static_cast<double>(u.times), static_cast<double>(u.worst_ns) / 1e3, what < 0x100 ? name(what) : kNames[what - 0x100]);
        s += b;
    }
    return s;
}

} // namespace nexus::kernel
