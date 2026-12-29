// SPDX-License-Identifier: GPL-3.0-or-later
// common/thread_sampler.h on Windows: a thread that works in one function, and sleeps in another one, is found in both, with
// the function that called them. Original NEXUS code.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "common/named_thread.h"
#include "common/thread_sampler.h"
#include "common/types.h"

#ifndef _WIN32
int main() { std::printf("test_thread_sampler: for Windows only\n"); return 77; }
#else
using namespace nexus;
namespace {
std::atomic<bool> stop{false};
volatile u64 sink = 0;
[[gnu::noinline]] void Works() { for (u64 k = 0; k < 30'000'000 && !stop; ++k) { sink = sink * 31 + k; if (!(k & 0xFFFFFF)) SwitchToThread(); } } // (it calls something: a function that does not need have no entry in the unwind tables)
[[gnu::noinline]] void Sleeps() { Sleep(60); sink = sink + 1; }
[[gnu::noinline]] void Calls() { volatile char room[3000]; room[0] = 1; while (!stop) { Works(); Sleeps(); } room[1] = room[0]; }
double Share(const std::string& s, size_t from, const void* f) { // of the place in the list
    char b[40];
    const u64 base = reinterpret_cast<u64>(GetModuleHandleW(nullptr));
    std::snprintf(b, sizeof b, "%% +%llX", static_cast<unsigned long long>(reinterpret_cast<u64>(f) - base));
    double all = 0;
    for (size_t at = from; (at = s.find(b, at)) != std::string::npos; ++at) {
        const char after = s[at + std::string(b).size()];
        if (after != ';' && after != ' ') continue;
        const size_t begin = s.rfind(' ', at);
        all += std::atof(s.c_str() + begin);
    }
    return all;
}
} // namespace
int main() {
    std::thread t([] { const NamedThread mine("worker"); Calls(); });
    std::string s;
    {
        ThreadSampler look("worker");
        std::this_thread::sleep_for(std::chrono::seconds(4));
        s = look.List(20);
    }
    stop = true;
    t.join();
    std::printf("%s\n", s.c_str());
    const size_t with = s.find("with what it called");
    const std::string alone = s.substr(0, with);
    const double works = Share(alone, 0, reinterpret_cast<const void*>(&Works)), sleeps = Share(alone, 0, reinterpret_cast<const void*>(&Sleeps)), calls = Share(s, with, reinterpret_cast<const void*>(&Calls));
    const bool good = works > 10 && sleeps > 10 && works + sleeps > 95 && calls > 95;
    std::printf("test_thread_sampler: works %.1f, sleeps %.1f, their caller %.1f: %s\n", works, sleeps, calls, good ? "0 failures" : "1 failures");
    return good ? 0 : 1;
}
#endif
