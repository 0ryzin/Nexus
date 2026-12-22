// SPDX-License-Identifier: GPL-3.0-or-later
// Two emulated cores on two host threads with a recompiler each (jit::SharedCode): one runs all the time while
// the other side rewrites the code it calls, remaps the page it reads and takes its write permission away.
// After it was told (a flag with release semantics), the running core must see only the new state. Original NEXUS code.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <thread>

#include "jit/jit.h"
#include "memory/address_space.h"

using namespace nexus;

static int checks = 0, failures = 0;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL "); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

namespace {
constexpr u64 kCode = 0x10000, kFunction = 0x20000, kFlag = 0x30000, kOut = 0x31000, kPage = 0x40000;
const u32 kProgram[] = {
    0xC8DFFC04, // loop: ldar x4, [x0]      the flag
    0xEB05009F, //       cmp x4, x5
    0x54FFFFC0, //       b.eq loop
    0xAA0403E5, //       mov x5, x4
    0xD5033FDF, //       isb
    0xD63F0060, //       blr x3             the function that changes
    0xF9400027, //       ldr x7, [x1]       the page that is remapped
    0xF9000446, //       str x6, [x2, #8]
    0xF9000847, //       str x7, [x2, #16]
    0xC89FFC44, //       stlr x4, [x2]
    0x17FFFFF6, //       b loop
};
struct Observer final : mem::WriteObserver {
    jit::SharedCode& shared;
    explicit Observer(jit::SharedCode& s) : shared(s) {}
    void OnGuestWrite(u64 a, size_t n) override { shared.Changed(a, n); }
};
} // namespace

int main(int argc, char** argv) {
    const u64 rounds = argc > 1 ? std::strtoull(argv[1], nullptr, 0) : 3000;
    if (!jit::Jit::HostSupported()) { std::printf("test_cores: no recompiler for this host, skipped\n"); return 0; }
    mem::AddressSpace m(39);
    jit::SharedCode shared;
    Observer observer(shared);
    m.AddWriteObserver(&observer);
    mem::BlockPtr function, data, out, pages[2];
    m.MapNew(kCode, 0x1000, mem::PermRWX);
    m.MapNew(kFunction, 0x1000, mem::PermRWX, 0, &function);
    m.MapNew(kFlag, 0x1000, mem::PermRW, 0, &data);
    m.MapNew(kOut, 0x1000, mem::PermRW, 0, &out);
    for (auto& p : pages) p = std::make_shared<mem::MemoryBlock>(0x1000);
    m.Map(kPage, 0x1000, pages[0], 0, mem::PermRW);
    m.Write(kCode, kProgram, sizeof kProgram);
    const u32 ret = 0xD65F03C0;
    m.Write(kFunction + 4, &ret, 4);

    std::atomic<bool> stop{false}, ended{false};
    cpu::HaltInfo halt;
    // the other core's recompiler exists as well, so that a change is told to the right one
    jit::Jit other(m);
    other.Share(shared);
    std::thread core([&] {
        jit::Jit j(m);
        j.Share(shared);
        cpu::State& s = j.state();
        s.pc = kCode; s.x[0] = kFlag; s.x[1] = kPage; s.x[2] = kOut; s.x[3] = kFunction;
        while (!stop) {
            halt = j.Run(20000);
            if (halt.reason != cpu::Halt::StepLimit) break;
        }
        ended = true;
    });
    const auto word = [](const mem::BlockPtr& b, u64 off) { return reinterpret_cast<u64*>(b->data() + off); };
    const auto wait_for = [&](auto&& done) { // up to 20 s
        const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(20);
        while (!done()) { if (std::chrono::steady_clock::now() > end) return false; std::this_thread::yield(); }
        return true;
    };
    u64 stale_code = 0, stale_page = 0, constant = 0;
    for (u64 n = 1; n <= rounds; ++n) {
        const u32 movz = 0xD2800006u | static_cast<u32>(n & 0xFFFF) << 5; // movz x6, #n
        if (n % 3) constant = n & 0xFFFF; // (in every third round only the mapping changes)
        if (n % 3 == 1) m.Write(kFunction, &movz, 4); // the kernel or a service writes it
        if (n % 3 == 2) { // guest code on another core writes it through its own fast path, then IC IVAU
            __atomic_store_n(reinterpret_cast<u32*>(function->data()), movz, __ATOMIC_RELEASE);
            shared.Changed(kFunction, 64);
        }
        __atomic_store_n(word(pages[n & 1], 0), n, __ATOMIC_RELEASE);
        m.Unmap(kPage, 0x1000);
        m.Map(kPage, 0x1000, pages[n & 1], 0, mem::PermRW);
        __atomic_store_n(word(pages[~n & 1], 0), ~u64{0}, __ATOMIC_RELEASE); // nobody may read this one any more
        __atomic_store_n(word(data, 0), n, __ATOMIC_RELEASE);
        if (!wait_for([&] { return ended || __atomic_load_n(word(out, 0), __ATOMIC_ACQUIRE) == n; }) || ended) { CHECK(false, "the core stopped answering in round %llu (halt %d)", (unsigned long long)n, static_cast<int>(halt.reason)); break; }
        stale_code += __atomic_load_n(word(out, 8), __ATOMIC_ACQUIRE) != constant;
        stale_page += __atomic_load_n(word(out, 16), __ATOMIC_ACQUIRE) != n;
    }
    CHECK(stale_code == 0, "code that another core changed: %llu of %llu rounds ran the old one", (unsigned long long)stale_code, (unsigned long long)rounds);
    CHECK(stale_page == 0, "a page that was remapped: %llu of %llu rounds read the old one", (unsigned long long)stale_page, (unsigned long long)rounds);

    // no write permission any more: the next store faults, although the core has just stored there
    const u64 before = *word(out, 0);
    m.Protect(kOut, 0x1000, mem::PermR);
    __atomic_store_n(word(data, 0), rounds + 1, __ATOMIC_RELEASE);
    CHECK(wait_for([&] { return ended.load(); }), "a store to a page made read-only stops the core");
    stop = true;
    core.join();
    CHECK(halt.reason == cpu::Halt::MemoryFault && halt.fault == MemFault::Permission && halt.addr == kOut + 8 && *word(out, 0) == before, "it is a permission fault at the store (halt %d, address %llx)", static_cast<int>(halt.reason), (unsigned long long)halt.addr);
    m.RemoveWriteObserver(&observer);
    std::printf("test_cores: %d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
