// SPDX-License-Identifier: GPL-3.0-or-later
#include "common/thread_sampler.h"

#ifndef _WIN32
namespace nexus {
struct ThreadSampler::Impl {};
ThreadSampler::ThreadSampler(std::string) {}
ThreadSampler::~ThreadSampler() = default;
std::string ThreadSampler::List(unsigned, Of) const { return {}; }
} // namespace nexus
#else

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "common/named_thread.h"
#include "common/types.h"

namespace nexus {
namespace {
struct Module { u64 lo = 0, hi = 0; std::string name; };
Module ModuleAt(u64 at) {
    HMODULE m = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCWSTR>(at), &m)) return {};
    const u8* const base = reinterpret_cast<const u8*>(m);
    const auto* const dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    const auto* const nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(m, path, MAX_PATH);
    const wchar_t* name = std::wcsrchr(path, L'\\');
    name = name ? name + 1 : path;
    Module r{reinterpret_cast<u64>(base), reinterpret_cast<u64>(base) + nt->OptionalHeader.SizeOfImage, {}};
    for (; *name; ++name) r.name += *name < 128 ? static_cast<char>(*name) : '?';
    return r;
}
// The start of the function an address of the engine is in.
u64 FunctionOf(u64 at) {
    DWORD64 base = 0;
    const RUNTIME_FUNCTION* f = RtlLookupFunctionEntry(at, &base, nullptr);
    while (f && f->UnwindData & 1) f = reinterpret_cast<const RUNTIME_FUNCTION*>(base + (f->UnwindData & ~1u)); // (a part of another one)
    return f ? base + f->BeginAddress : at;
}
} // namespace

struct ThreadSampler::Impl {
    std::string name;
    Module own = ModuleAt(reinterpret_cast<u64>(&ModuleAt));
    std::map<u64, Module> others; // by where they start
    struct Counts {
        std::map<std::pair<u64, std::string>, u64> alone; // function (0: none on the stack), the module it was in when not the engine
        std::map<u64, u64> all;
        void Add(u64 f, const std::string& outside, const std::vector<u64>& chain, u64 lo) {
            ++alone[{f, outside}];
            for (u64 x : std::set<u64>(chain.begin(), chain.end())) ++all[x - lo];
        }
    } heavy, slow, now, before; // the last looks, kLooks at most, and as many before them: how a game starts says little about how it plays
    static constexpr u64 kLooks = 4000;
    u64 looks = 0, heavy_looks = 0, slow_looks = 0; // in `now`, in `heavy` and `slow` (all of the session)
    mutable std::mutex m;
    std::condition_variable cv;
    bool stop = false;
    std::thread worker;

    void Run() {
        std::vector<u8> stack(96 << 10); // (the last 64 KiB stay zeros: a frame can reach past what was copied)
        constexpr size_t kCopied = 32 << 10;
        std::unique_lock<std::mutex> l(m);
        while (!cv.wait_for(l, std::chrono::milliseconds(10), [&] { return stop; })) {
            l.unlock();
            alignas(16) CONTEXT c{};
            size_t have = 0;
            // Between suspending and resuming nothing may take a lock: the thread can have it.
            NamedThread::With(name, [&](HANDLE t) {
                c.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
                if (SuspendThread(t) == static_cast<DWORD>(-1)) return;
                if (GetThreadContext(t, &c)) {
                    SIZE_T got = 0;
                    for (size_t n = kCopied; n >= 512 && !have; n /= 2) if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(c.Rsp), stack.data(), n, &got)) have = got;
                }
                ResumeThread(t);
            });
            if (have) Note(c, stack.data(), have);
            l.lock();
        }
    }
    // The functions of the engine on the way to `c`, the innermost first: unwound from a copy of the stack, with every pointer into
    // it turned to the copy. (Looking for return addresses alone finds old ones that were left there.)
    std::vector<u64> Chain(CONTEXT c, const u8* stack, size_t bytes) const {
        std::vector<u64> chain;
        const u64 real = c.Rsp, copy = reinterpret_cast<u64>(stack);
        const auto turn = [&] { for (DWORD64* r : {&c.Rsp, &c.Rbp, &c.Rbx, &c.Rsi, &c.Rdi, &c.R12, &c.R13, &c.R14, &c.R15}) if (*r >= real && *r < real + bytes) *r = *r - real + copy; };
        turn();
        for (int k = 0; k < 64 && c.Rip && c.Rsp >= copy && c.Rsp + 8 <= copy + bytes; ++k) {
            DWORD64 base = 0;
            if (c.Rip >= own.lo && c.Rip < own.hi) chain.push_back(FunctionOf(c.Rip));
            if (RUNTIME_FUNCTION* f = RtlLookupFunctionEntry(c.Rip, &base, nullptr)) {
                while (f->UnwindData & 1) f = reinterpret_cast<RUNTIME_FUNCTION*>(base + (f->UnwindData & ~1u));
                const DWORD64* const regs = &c.Rax; // (in the order of their numbers)
                if (const unsigned by = reinterpret_cast<const u8*>(base + f->UnwindData)[3] & 15; by && (regs[by] < copy || regs[by] >= copy + bytes)) break; // its frame is not in the copy
                f = RtlLookupFunctionEntry(c.Rip, &base, nullptr);
                void* data = nullptr;
                DWORD64 frame = 0;
                RtlVirtualUnwind(0, base, c.Rip, f, &c, &data, &frame, nullptr);
            } else if (!k) { // a function that needs no frame, or generated code
                std::memcpy(&c.Rip, reinterpret_cast<const void*>(c.Rsp), 8);
                c.Rsp += 8;
            } else break;
            turn();
        }
        return chain;
    }
    void Note(const CONTEXT& c, const u8* stack, size_t bytes) {
        const u64 rip = c.Rip;
        std::string outside;
        if (rip < own.lo || rip >= own.hi) {
            auto it = others.upper_bound(rip);
            if (it == others.begin() || rip >= std::prev(it)->second.hi) {
                Module o = ModuleAt(rip);
                if (o.name.empty()) o = {rip & ~u64{0xFFFF}, (rip & ~u64{0xFFFF}) + 0x10000, "generated code"};
                it = std::next(others.emplace(o.lo, o).first);
            }
            outside = std::prev(it)->second.name;
        }
        const std::vector<u64> chain = outside == "generated code" ? std::vector<u64>{} : Chain(c, stack, bytes);
        std::lock_guard<std::mutex> g(m);
        if (looks >= kLooks) { before = std::move(now); now = {}; looks = 0; }
        ++looks;
        const u64 f = chain.empty() ? 0 : chain[0] - own.lo;
        now.Add(f, outside, chain, own.lo);
        if (heavy_now.load(std::memory_order_relaxed)) { heavy.Add(f, outside, chain, own.lo); ++heavy_looks; }
        const long long last = picture_at.load(std::memory_order_relaxed);
        if (last && std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count() - last > kSlowMs) { slow.Add(f, outside, chain, own.lo); ++slow_looks; }
    }
};

ThreadSampler::ThreadSampler(std::string thread) : impl_(std::make_unique<Impl>()) {
    impl_->name = std::move(thread);
    impl_->worker = std::thread([this] { impl_->Run(); });
}
ThreadSampler::~ThreadSampler() {
    { std::lock_guard<std::mutex> g(impl_->m); impl_->stop = true; }
    impl_->cv.notify_all();
    impl_->worker.join();
}
std::string ThreadSampler::List(unsigned most, Of of) const {
    std::lock_guard<std::mutex> g(impl_->m);
    Impl::Counts all = of == Of::Heavy ? impl_->heavy : of == Of::Slow ? impl_->slow : impl_->now;
    if (of == Of::Last) {
        for (const auto& [k, n] : impl_->before.alone) all.alone[k] += n;
        for (const auto& [k, n] : impl_->before.all) all.all[k] += n;
    }
    const u64 looks = of == Of::Heavy ? impl_->heavy_looks : of == Of::Slow ? impl_->slow_looks : impl_->looks + (impl_->before.alone.empty() ? 0 : Impl::kLooks);
    if (!looks) return {};
    char b[240];
    std::snprintf(b, sizeof b, "where the thread \"%s\" was, of %s %llu looks (places in %s):", impl_->name.c_str(), of == Of::Heavy ? "the pictures with much to draw," : of == Of::Slow ? "the times without a picture for 150 ms and more," : "the last", static_cast<unsigned long long>(looks), impl_->own.name.c_str());
    std::string s = b;
    const auto part = [&](u64 n) { return 100.0 * static_cast<double>(n) / static_cast<double>(looks); };
    std::vector<std::pair<u64, std::string>> v;
    for (const auto& [k, n] : all.alone) {
        std::snprintf(b, sizeof b, "+%llX%s%s", static_cast<unsigned long long>(k.first), k.second.empty() ? "" : " in ", k.second.c_str());
        v.emplace_back(n, b);
    }
    std::sort(v.rbegin(), v.rend());
    s += "\n    itself:";
    for (size_t k = 0; k < v.size() && k < most; ++k) { std::snprintf(b, sizeof b, " %.1f%% ", part(v[k].first)); s += (k % 6 ? b : "\n       " + std::string(b)) + v[k].second + ";"; }
    v.clear();
    for (const auto& [f, n] : all.all) { std::snprintf(b, sizeof b, "+%llX", static_cast<unsigned long long>(f)); v.emplace_back(n, b); }
    std::sort(v.rbegin(), v.rend());
    s += "\n    with what it called:";
    for (size_t k = 0; k < v.size() && k < most * 2; ++k) { std::snprintf(b, sizeof b, " %.1f%% ", part(v[k].first)); s += (k % 10 ? b : "\n       " + std::string(b)) + v[k].second + ";"; }
    return s;
}

} // namespace nexus
#endif
