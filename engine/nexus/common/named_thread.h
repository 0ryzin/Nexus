// SPDX-License-Identifier: GPL-3.0-or-later
// How much of a processor the engine's main threads use, one by one, for the performance log: which of them a slow game
// waits for. Original NEXUS code.
#pragma once
#include <mutex>
#include <string>
#include <utility>
#include <vector>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#undef Yield // (a macro of nothing; the GPU has a function of that name)
#else
#include <ctime>
#include <pthread.h>
#endif

namespace nexus {

// The calling thread makes something that the game can do without for a moment: the game's own threads come first.
inline void AfterTheGame() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
#endif
}

// The calling thread seldom runs, and must when everything else is stuck.
inline void BeforeTheGame() {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
#endif
}

class NamedThread { // on the thread itself, for as long as it runs
public:
    explicit NamedThread(std::string name) : name_(std::move(name)) {
#ifdef _WIN32
        DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &thread_, 0, FALSE, DUPLICATE_SAME_ACCESS);
#else
        pthread_getcpuclockid(pthread_self(), &clock_);
#endif
        std::lock_guard<std::mutex> g(Lock());
        All().push_back(this);
    }
    ~NamedThread() {
        std::lock_guard<std::mutex> g(Lock());
        std::erase(All(), this);
#ifdef _WIN32
        CloseHandle(thread_);
#endif
    }
    NamedThread(const NamedThread&) = delete;
    NamedThread& operator=(const NamedThread&) = delete;
    // Seconds of processor time so far, by name.
    static std::vector<std::pair<std::string, double>> Times() {
        std::lock_guard<std::mutex> g(Lock());
        std::vector<std::pair<std::string, double>> out;
        for (const NamedThread* t : All()) out.emplace_back(t->name_, t->Seconds());
        return out;
    }

#ifdef _WIN32
    // Calls f with the handle of the thread of that name, if there is one; it stays while f runs.
    template <typename F> static void With(const std::string& name, F&& f) {
        std::lock_guard<std::mutex> g(Lock());
        for (const NamedThread* t : All()) if (t->name_ == name) { f(t->thread_); return; }
    }
#endif

private:
    double Seconds() const {
#ifdef _WIN32
        FILETIME a, b, k, u;
        if (!GetThreadTimes(thread_, &a, &b, &k, &u)) return 0;
        const auto t = [](const FILETIME& f) { return static_cast<double>(static_cast<unsigned long long>(f.dwHighDateTime) << 32 | f.dwLowDateTime) / 1e7; };
        return t(k) + t(u);
#else
        timespec t{};
        return clock_gettime(clock_, &t) ? 0 : static_cast<double>(t.tv_sec) + static_cast<double>(t.tv_nsec) / 1e9;
#endif
    }
    static std::mutex& Lock() { static auto* const m = new std::mutex; return *m; }
    static std::vector<NamedThread*>& All() { static auto* const v = new std::vector<NamedThread*>; return *v; } // never freed: a thread may end after the program's statics have
    std::string name_;
#ifdef _WIN32
    HANDLE thread_ = nullptr;
#else
    clockid_t clock_{};
#endif
};

} // namespace nexus
