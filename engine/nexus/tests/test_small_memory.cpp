// SPDX-License-Identifier: GPL-3.0-or-later
// operator new for small objects: every object its own, whichever thread drops it; how long it takes.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "common/small_memory.h"

namespace {
int checks = 0, failures = 0;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)
struct Thing { unsigned char* p; std::size_t n; unsigned char mark; };
std::mutex lock;
std::deque<Thing> passed;
std::atomic<int> wrong{0};
void Drop(const Thing& t) { for (std::size_t i = 0; i < t.n; ++i) wrong += t.p[i] != t.mark; delete[] t.p; }
void Work(unsigned seed) {
    std::mt19937 rnd(seed);
    std::vector<Thing> own;
    for (int k = 0; k < 200000; ++k) {
        if (own.size() < 300 && rnd() % 2) {
            const std::size_t n = rnd() % 8 ? rnd() % 200 : rnd() % 3000;
            Thing t{new unsigned char[n], n, static_cast<unsigned char>(rnd())};
            wrong += reinterpret_cast<std::size_t>(t.p) % 16 != 0;
            std::memset(t.p, t.mark, n);
            own.push_back(t);
        } else if (!own.empty()) {
            std::swap(own[rnd() % own.size()], own.back());
            const Thing t = own.back();
            own.pop_back();
            if (rnd() % 4) { Drop(t); continue; }
            Thing other{};
            { const std::lock_guard<std::mutex> g(lock); passed.push_back(t); if (passed.size() > 500) { other = passed.front(); passed.pop_front(); } }
            if (other.p) Drop(other);
        }
    }
    for (const Thing& t : own) Drop(t);
}
} // namespace

int main() {
    for (unsigned round = 0; round < 3; ++round) {
        std::vector<std::thread> all;
        for (unsigned k = 0; k < 6; ++k) all.emplace_back(Work, round * 10 + k);
        for (auto& t : all) t.join();
    }
    for (const Thing& t : passed) Drop(t);
    passed.clear();
    CHECK(!wrong, "%d bytes of objects were someone else's", wrong.load());
    const std::size_t after = nexus::SmallMemory();
    CHECK(after && after < std::size_t{64} << 20, "%zu bytes for small objects", after);
    { // the same work over and over takes no more memory
        for (int k = 0; k < 50; ++k) { std::map<int, std::string> m; for (int i = 0; i < 2000; ++i) m[i] = std::string(static_cast<std::size_t>(i % 90), 'x'); }
        const std::size_t first = nexus::SmallMemory();
        for (int k = 0; k < 200; ++k) { std::map<int, std::string> m; for (int i = 0; i < 2000; ++i) m[i] = std::string(static_cast<std::size_t>(i % 90), 'x'); }
        CHECK(nexus::SmallMemory() == first, "memory grows: %zu, then %zu", first, nexus::SmallMemory());
    }
    const auto time = [](auto&& f) { const auto a = std::chrono::steady_clock::now(); f(); return std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - a).count(); };
    void* volatile kept[16] = {};
    const double own = time([&] { for (int i = 0; i < 4000000; ++i) { void* volatile& p = kept[i & 15]; operator delete(p); p = operator new(static_cast<std::size_t>(16 + (i * 37 & 511))); } }) / 4000000;
    for (void* volatile& p : kept) { operator delete(p); p = nullptr; }
    const double theirs = time([&] { for (int i = 0; i < 4000000; ++i) { void* volatile& p = kept[i & 15]; std::free(p); p = std::malloc(static_cast<std::size_t>(16 + (i * 37 & 511))); } }) / 4000000;
    for (void* volatile& p : kept) std::free(p);
    std::printf("small memory: %d checks, %d failures; %.1f ns for an object, %.1f ns from the system\n", checks, failures, own, theirs);
    return failures != 0;
}
