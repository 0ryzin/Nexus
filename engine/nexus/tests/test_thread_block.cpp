// SPDX-License-Identifier: GPL-3.0-or-later
// What each thread keeps for itself (common/thread_block.h): every thread has its own, finds it again, and on Windows finds it
// without a library call, also in a process that has used up the first 64 slots before the engine is there (as NEXUS's
// own has: the browser, the graphics driver). Original NEXUS code.
#include <chrono>
#include <cstdio>
#include <set>
#include <thread>
#include <vector>

#include "common/thread_block.h"
#if defined(_WIN32)
#include <windows.h>
#endif

using namespace nexus;

int main(int argc, char**) {
    int checks = 0, failures = 0;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL "); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)
#if defined(_WIN32)
    if (argc < 2) for (int k = 0; k < 80; ++k) TlsAlloc();
#else
    (void)argc;
#endif
    const unsigned own = MyThread().number;
    std::vector<unsigned> numbers(8, own);
    std::vector<int> lost(8, 0);
    for (int round = 0; round < 3; ++round) { // (threads that end give their slot back empty)
        std::vector<std::thread> threads;
        for (unsigned t = 0; t < 8; ++t)
            threads.emplace_back([&, t] {
                ThreadBlock* const mine = &MyThread();
                numbers[t] = mine->number;
                for (int k = 0; k < 10000; ++k) lost[t] += &MyThread() != mine;
            });
        for (std::thread& t : threads) t.join();
        CHECK(std::set<unsigned>(numbers.begin(), numbers.end()).size() == 8 && !std::set<unsigned>(numbers.begin(), numbers.end()).count(own), "each thread has a block of its own");
    }
    int all = 0;
    for (const int l : lost) all += l;
    CHECK(!all && MyThread().number == own, "a thread finds its block again: %d times not", all);
    const auto from = std::chrono::steady_clock::now();
    unsigned sum = 0;
    for (int k = 0; k < 10'000'000; ++k) { sum += MyThread().number; __asm__ volatile("" : "+r"(sum)); }
    const double ns = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - from).count() / 1e7;
#if defined(_WIN32) && defined(__x86_64__) && !defined(_MSC_VER)
    CHECK(thread_block::slot != 0, "its place is known without asking the system");
    std::printf("slot %x\n", thread_block::slot);
#endif
    std::printf("thread blocks: %d checks, %d failures, %.1f ns each\n", checks, failures, ns);
    return failures ? 1 : 0;
}
