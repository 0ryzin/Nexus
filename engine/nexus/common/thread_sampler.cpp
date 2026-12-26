// SPDX-License-Identifier: GPL-3.0-or-later
#include "common/thread_sampler.h"

#ifndef _WIN32
namespace nexus {
struct ThreadSampler::Impl {};
ThreadSampler::ThreadSampler(std::string) {}
ThreadSampler::~ThreadSampler() = default;
std::string ThreadSampler::List(unsigned) const { return {}; }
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
    std::map<std::pair<u64, std::string>, u64> alone; // function (0: none on the stack), the module it was in when not the engine
    std::map<u64, u64> all;
    u64 looks = 0;
    mutable std::mutex m;
    std::condition_variable cv;
    bool stop = false;
    std::thread worker;

    void Run() {
        std::vector<u8> stack(32 << 10);
        std::unique_lock<std::mutex> l(m);
        while (!cv.wait_for(l, std::chrono::milliseconds(10), [&] { return stop; })) {
            l.unlock();
            u64 rip = 0;
            size_t have = 0;
            // Between suspending and resuming nothing may take a lock: the thread can have it.
            NamedThread::With(name, [&](HANDLE t) {
                alignas(16) CONTEXT c{};
                c.ContextFlags = CONTEXT_CONTROL;
                if (SuspendThread(t) == static_cast<DWORD>(-1)) return;
                if (GetThreadContext(t, &c)) {
                    rip = c.Rip;
                    SIZE_T got = 0;
                    for (size_t n = stack.size(); n >= 512 && !have; n /= 2) if (ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(c.Rsp), stack.data(), n, &got)) have = got;
                }
                ResumeThread(t);
            });
            if (rip) Note(rip, stack.data(), have);
            l.lock();
        }
    }
    // An address in the engine behind a call: with what is found on a stack by looking alone, some are old ones that were left there.
    bool Returns(u64 at) const {
        if (at < own.lo + 0x1000 + 8 || at >= own.hi) return false;
        const u8* const p = reinterpret_cast<const u8*>(at);
        MEMORY_BASIC_INFORMATION mi{};
        if (!VirtualQuery(p - 8, &mi, sizeof mi) || !(mi.Protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE))) return false;
        if (p[-5] == 0xE8) return true;
        for (int n = 2; n <= 7; ++n) if (p[-n] == 0xFF && (p[-n + 1] >> 3 & 7) == 2) return true;
        return false;
    }
    void Note(u64 rip, const u8* stack, size_t bytes) {
        std::string outside;
        std::vector<u64> chain;
        if (rip >= own.lo && rip < own.hi) chain.push_back(FunctionOf(rip));
        else {
            auto it = others.upper_bound(rip);
            if (it == others.begin() || rip >= std::prev(it)->second.hi) {
                Module o = ModuleAt(rip);
                if (o.name.empty()) o = {rip & ~u64{0xFFFF}, (rip & ~u64{0xFFFF}) + 0x10000, "generated code"};
                it = std::next(others.emplace(o.lo, o).first);
            }
            outside = std::prev(it)->second.name;
        }
        for (size_t k = 0; k + 8 <= bytes && chain.size() < 48; k += 8) {
            u64 at;
            std::memcpy(&at, stack + k, 8);
            if (Returns(at)) chain.push_back(FunctionOf(at));
        }
        std::lock_guard<std::mutex> g(m);
        ++looks;
        ++alone[{chain.empty() ? 0 : chain[0] - own.lo, outside}];
        for (u64 f : std::set<u64>(chain.begin(), chain.end())) ++all[f - own.lo];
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
std::string ThreadSampler::List(unsigned most) const {
    std::lock_guard<std::mutex> g(impl_->m);
    if (!impl_->looks) return {};
    char b[200];
    std::snprintf(b, sizeof b, "where the thread \"%s\" was, of %llu looks (places in %s):", impl_->name.c_str(), static_cast<unsigned long long>(impl_->looks), impl_->own.name.c_str());
    std::string s = b;
    const auto part = [&](u64 n) { return 100.0 * static_cast<double>(n) / static_cast<double>(impl_->looks); };
    std::vector<std::pair<u64, std::string>> v;
    for (const auto& [k, n] : impl_->alone) {
        std::snprintf(b, sizeof b, "+%llX%s%s", static_cast<unsigned long long>(k.first), k.second.empty() ? "" : " in ", k.second.c_str());
        v.emplace_back(n, b);
    }
    std::sort(v.rbegin(), v.rend());
    s += "\n    itself:";
    for (size_t k = 0; k < v.size() && k < most; ++k) { std::snprintf(b, sizeof b, " %.1f%% ", part(v[k].first)); s += (k % 6 ? b : "\n       " + std::string(b)) + v[k].second + ";"; }
    v.clear();
    for (const auto& [f, n] : impl_->all) { std::snprintf(b, sizeof b, "+%llX", static_cast<unsigned long long>(f)); v.emplace_back(n, b); }
    std::sort(v.rbegin(), v.rend());
    s += "\n    with what it called:";
    for (size_t k = 0; k < v.size() && k < most * 2; ++k) { std::snprintf(b, sizeof b, " %.1f%% ", part(v[k].first)); s += (k % 10 ? b : "\n       " + std::string(b)) + v[k].second + ";"; }
    return s;
}

} // namespace nexus
#endif
