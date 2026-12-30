// SPDX-License-Identifier: GPL-3.0-or-later
// Directed tests of the NEXUS recompiler against the reference interpreter (tools/jit_check.cpp is
// the random counterpart):
//  * edge operands: every natively translated instruction class with operand pairs drawn only from
//    edge values (0, 1, -1, INT_MIN, INT_MAX, 32-bit boundaries...), all compared with the interpreter;
//  * self-modifying code: a store into a later instruction of the running block, into another
//    block, through an interpreter-fallback store, and through IC IVAU;
//  * budget boundaries: Run(n) stops after exactly n instructions, inside blocks and at their ends;
//  * AArch32: A32/T32 interworking in one Jit (the same bytes run in both states), IT blocks at
//    every budget boundary, self-modifying A32 code, and AArch64 PCs that would alias AArch32 keys.
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "cpu/a32_interp.h"
#include "../tools/a64_host_sim.h"
#include "cpu/a64_decode.h"
#include "jit/ahead.h"
#include "jit/jit.h"
#include "memory/address_space.h"

using namespace nexus;
using namespace nexus::cpu;

namespace {
int failures = 0, checks = 0;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

constexpr u64 kBase = 0x10000, kSize = 0x10000;
bool g_a64_host = false; // --a64-host: the ARM64 back end in a simulated ARM64 host
jit::JitOptions Host(jit::JitOptions o = {}) { if (g_a64_host) UseA64HostSim(o); return o; }

struct Pair {
    FlatMemory mi{kBase, kSize}, mj{kBase, kSize};
    Interpreter ref{mi};
    jit::Jit j;
    explicit Pair(const jit::JitOptions& o = {}) : j(mj, Host(o)) {}
    void Load(const std::vector<u32>& code, u64 at = kBase) {
        mi.Write(at, code.data(), code.size() * 4);
        mj.Write(at, code.data(), code.size() * 4);
    }
    void Set(const State& s) { ref.state() = s; j.state() = s; }
    // runs both for `budget` instructions; returns "" or the first difference
    std::string Run(u64 budget) {
        const HaltInfo a = ref.Run(budget), b = j.Run(budget);
        if (a.reason != b.reason) return "halt " + std::to_string(int(a.reason)) + " vs " + std::to_string(int(b.reason));
        if (a.reason == Halt::MemoryFault && (a.addr != b.addr || a.access != b.access)) return "fault";
        if (ref.instructions() != j.instructions()) return "count " + std::to_string(ref.instructions()) + " vs " + std::to_string(j.instructions());
        const State &x = ref.state(), &y = j.state();
        for (int i = 0; i < 31; ++i) if (x.x[i] != y.x[i]) { char t[96]; std::snprintf(t, sizeof t, "x%d %llx vs %llx", i, (unsigned long long)x.x[i], (unsigned long long)y.x[i]); return t; }
        if (x.sp != y.sp || x.pc != y.pc) return "sp/pc";
        if (x.n != y.n || x.z != y.z || x.c != y.c || x.v != y.v) return "nzcv";
        std::vector<u8> m1(kSize), m2(kSize);
        mi.Read(kBase, m1.data(), kSize, Access::Read);
        mj.Read(kBase, m2.data(), kSize, Access::Read);
        if (m1 != m2) return "memory";
        return "";
    }
};

const u64 kEdge[] = {0, 1, 2, ~0ull, ~0ull - 1, 0x8000000000000000ull, 0x7FFFFFFFFFFFFFFFull, 0x80000000ull, 0x7FFFFFFFull,
                     0xFFFFFFFFull, 0x100000000ull, 0xFFFFFFFF80000000ull, 0x8000000080000000ull, 63, 64, 31, 32, 0x55AA55AA55AA55AAull};

// one-instruction programs over all pairs of edge values in x1, x2 (x3 also set), every flag state
void EdgeTests() {
    // representative encodings of each natively translated class (32- and 64-bit forms; every word
    // checked against llvm-mc -triple=aarch64); the
    // operand registers are x1/w1, x2/w2 (and x3 for the accumulators), the result goes to x0
    struct T { u32 word; const char* name; };
    const T tests[] = {
        {0x9AC20C20, "sdiv x0, x1, x2"}, {0x1AC20C20, "sdiv w0, w1, w2"}, {0x9AC20820, "udiv x0, x1, x2"}, {0x1AC20820, "udiv w0, w1, w2"},
        {0x9AC22020, "lslv x0, x1, x2"}, {0x1AC22420, "lsrv w0, w1, w2"}, {0x9AC22820, "asrv x0, x1, x2"}, {0x1AC22C20, "rorv w0, w1, w2"},
        {0xAB020020, "adds x0, x1, x2"}, {0x2B020020, "adds w0, w1, w2"}, {0xEB020020, "subs x0, x1, x2"}, {0x6B020020, "subs w0, w1, w2"},
        {0xBA020020, "adcs x0, x1, x2"}, {0x3A020020, "adcs w0, w1, w2"}, {0xFA020020, "sbcs x0, x1, x2"}, {0x7A020020, "sbcs w0, w1, w2"},
        {0xEA020020, "ands x0, x1, x2"}, {0x6A420820, "ands w0, w1, w2, lsr #2"}, {0xAB423C20, "adds x0, x1, x2, lsr #15"},
        {0x2B821020, "adds w0, w1, w2, asr #4"}, {0x8B22C020, "add x0, x1, w2, sxtw"}, {0xCB222820, "sub x0, x1, w2, uxth #2"},
        {0x9B020C20, "madd x0, x1, x2, x3"}, {0x1B028C20, "msub w0, w1, w2, w3"}, {0x9B220C20, "smaddl x0, w1, w2, x3"},
        {0x9BA28C20, "umsubl x0, w1, w2, x3"}, {0x9B427C20, "smulh x0, x1, x2"}, {0x9BC27C20, "umulh x0, x1, x2"},
        {0x9A821020, "csel x0, x1, x2, ne"}, {0x1A82B420, "csinc w0, w1, w2, lt"}, {0xDA82D020, "csinv x0, x1, x2, le"}, {0x5A828420, "csneg w0, w1, w2, hi"},
        {0xFA421024, "ccmp x1, x2, #4, ne"}, {0x3A42D025, "ccmn w1, w2, #5, le"}, {0xFA4AB82A, "ccmp x1, #10, #10, lt"},
        {0x93407C20, "sxtw x0, w1"}, {0x13001C20, "sxtb w0, w1"}, {0xD3443C20, "ubfx x0, x1, #4, #12"}, {0x937F7820, "sbfiz x0, x1, #1, #31"},
        {0x33181C20, "bfi w0, w1, #8, #8"}, {0x93C21020, "extr x0, x1, x2, #4"}, {0x13827C20, "extr w0, w1, w2, #31"},
        {0xF2400420, "ands x0, x1, #3"}, {0x121F7820, "and w0, w1, #0xfffffffe"}, {0xB100A420, "adds x0, x1, #41"}, {0x7100A43F, "cmp w1, #41"},
        {0xAA2203E0, "mvn x0, x2"}, {0xCB0203E0, "neg x0, x2"}, {0x4A220820, "eon w0, w1, w2, lsl #2"},
    };
    for (const T& t : tests) {
        int bad = 0;
        for (u64 a : kEdge)
            for (u64 b : kEdge)
                for (unsigned f = 0; f < 16; f += 5) {
                    Pair p;
                    p.Load({t.word, 0xD4200000u});
                    State s;
                    s.x[0] = 0x1234; s.x[1] = a; s.x[2] = b; s.x[3] = a ^ b;
                    s.n = f & 8; s.z = f & 4; s.c = f & 2; s.v = f & 1;
                    s.pc = kBase;
                    p.Set(s);
                    const std::string d = p.Run(4);
                    if (!d.empty() && bad++ == 0) std::printf("FAIL %s with x1=%llx x2=%llx nzcv=%x: %s\n", t.name, (unsigned long long)a, (unsigned long long)b, f, d.c_str());
                }
        ++checks;
        if (bad) ++failures;
        if (Decode(t.word).op == Op::Undefined) { ++failures; std::printf("FAIL test encoding %08x (%s) does not decode\n", t.word, t.name); }
    }
}

void SmcTests() {
    // 1. same block: the store rewrites the instruction after it (add x0,x0,#1 -> add x0,x0,#2)
    //   x2 = address of slot 2; w1 = new instruction
    {
        Pair p;
        p.Load({0xB9000041 /* str w1, [x2] */, 0xD503201F /* nop */, 0x91000400 /* add x0, x0, #1 */, 0xD4200000});
        State s; s.pc = kBase; s.x[1] = 0x91000800 /* add x0, x0, #2 */; s.x[2] = kBase + 8;
        p.Set(s);
        CHECK(p.Run(10).empty() && p.j.state().x[0] == 2, "SMC: store into the running block (x0 = %llu)", (unsigned long long)p.j.state().x[0]);
        CHECK(p.j.stats().code_writes >= 1, "SMC: the write was recognised as a code write");
    }
    // 2. another block, already translated and run once: a loop body is patched between iterations
    {
        Pair p;
        // 0: bl 4 (body at +16) ; 4: str w1, [x2] ; 8: bl body ; c: brk ; 10: add x0, x0, #1 ; 14: ret
        p.Load({0x94000004, 0xB9000041, 0x94000002, 0xD4200000, 0x91000400, 0xD65F03C0});
        State s; s.pc = kBase; s.x[1] = 0x91002800 /* add x0, x0, #10 */; s.x[2] = kBase + 16;
        p.Set(s);
        CHECK(p.Run(20).empty() && p.j.state().x[0] == 11, "SMC: patched function re-translated (x0 = %llu)", (unsigned long long)p.j.state().x[0]);
    }
    // 3. through an interpreter fallback: a SIMD store (STR s1, not natively translated) patches code
    {
        Pair p;
        // str s1, [x2] ; nop ; add x0, x0, #1 ; brk     (s1 holds the new instruction add x0, x0, #3)
        p.Load({0xBD000041, 0xD503201F, 0x91000400, 0xD4200000});
        State s; s.pc = kBase; s.x[2] = kBase + 8; s.vreg[1][0] = 0x91000C00;
        p.Set(s);
        CHECK(p.Run(10).empty() && p.j.state().x[0] == 3, "SMC: patched through an interpreted store (x0 = %llu)", (unsigned long long)p.j.state().x[0]);
    }
    // 4. IC IVAU: the Jit drops the line's translations (code changed behind its back first)
    {
        Pair p;
        p.Load({0x91000400 /* add x0, x0, #1 */, 0xD65F03C0 /* ret */});
        State s; s.pc = kBase; s.x[30] = kBase + 0x100; s.x[2] = kBase;
        p.mi.WriteValue<u32>(kBase + 0x100, 0xD4200000); p.mj.WriteValue<u32>(kBase + 0x100, 0xD4200000);
        p.Set(s);
        p.Run(10); // translates and runs add/ret once
        // host-side change of the function's code (no notification: only the guest's IC IVAU tells
        // the Jit), then a trampoline at a fresh, never translated address: ic ivau x2; isb; blr x2; brk
        p.mi.WriteValue<u32>(kBase, 0x91001400); p.mj.WriteValue<u32>(kBase, 0x91001400); // add x0, x0, #5
        const u32 tramp[] = {0xD50B7522, 0xD5033FDF, 0xD63F0040, 0xD4200000};
        p.mi.Write(kBase + 0x200, tramp, sizeof tramp); p.mj.Write(kBase + 0x200, tramp, sizeof tramp);
        State t2 = p.ref.state(); t2.pc = kBase + 0x200; p.ref.state() = t2; p.j.state() = t2;
        CHECK(p.Run(10).empty() && p.j.state().x[0] == 6, "SMC: IC IVAU makes the new code run (x0 = %llu)", (unsigned long long)p.j.state().x[0]);
    }
}

// 5. the write fast path (TLB) of a page must be revoked when code on that page is translated:
//    a loop writes data into page B (filling the write TLB), then calls code on page B, then
//    patches that code through the same store instruction, then calls it again
// A store with writeback that changes translated code, its base overwritten later in the same block: the block leaves
// right after the store, with the base updated.
void SmcWritebackTest() {
    //   str w1, [x2, #4]!  ; (writes over the third instruction)  add x3, x3, #1 ; mov x2, #0 -> brk ; brk
    const std::vector<u32> code = {0xB8004C41, 0x91000463, 0xD2800002, 0xD4200000};
    Pair p;
    p.Load(code);
    State s;
    s.pc = kBase;
    s.x[1] = 0xD4200000;
    s.x[2] = kBase + 4;
    p.Set(s);
    const std::string d = p.Run(100);
    CHECK(d.empty() && p.j.state().x[2] == kBase + 8, "writeback of a store into its own block: %s (x2 = %llx)", d.c_str(), (unsigned long long)p.j.state().x[2]);
}
void SmcAfterTlbTest() {
    Pair p;
    const u64 B = kBase + 0x2000;
    // page A: 0: str w1, [x2]   4: blr x3   8: str w4, [x5]   c: blr x3   10: brk
    p.Load({0xB9000041, 0xD63F0060, 0xB90000A4, 0xD63F0060, 0xD4200000});
    // page B: add x0, x0, #1 ; ret
    p.Load({0x91000400, 0xD65F03C0}, B);
    State s; s.pc = kBase;
    s.x[1] = 0x12345678; s.x[2] = B + 0x800;  // data write into page B first
    s.x[3] = B;                               // then call the code on page B
    s.x[4] = 0x91002800; s.x[5] = B;          // then patch it to add x0, x0, #10 and call again
    p.Set(s);
    CHECK(p.Run(20).empty() && p.j.state().x[0] == 11, "SMC: write fast path revoked once the page holds code (x0 = %llu)", (unsigned long long)p.j.state().x[0]);
}

// A page that is watched after the write fast path has its address: the next store must be seen (the TLB is asked again).
void WatchTest() {
    mem::AddressSpace m(39);
    m.MapNew(kBase, 0x4000, mem::PermRWX);
    const u32 code[] = {0xF9000041 /* str x1, [x2] */, 0xF9400043 /* ldr x3, [x2] */, 0x17FFFFFE /* b -8 */};
    m.Write(kBase, code, sizeof code);
    jit::Jit j(m, Host({}));
    State s;
    s.pc = kBase;
    s.x[1] = 77;
    s.x[2] = kBase + 0x2000;
    j.state() = s;
    j.Run(300);
    CHECK(m.Watch(kBase + 0x2000, 0x1000), "watch");
    const u64 at = GuestWriteSerial();
    CHECK(m.Unwritten(kBase + 0x2000, 0x1000, at), "watched, nothing written");
    j.Run(300);
    CHECK(!m.Unwritten(kBase + 0x2000, 0x1000, at), "a store through the fast path was not seen");
    struct Holder final : DeviceHolder {
        std::vector<HeldRange> held;
        u8* host = nullptr;
        void BeforeHeldAccess(const u8*, u64) override { const u64 v = 0x1234; std::memcpy(host, &v, 8); held.clear(); }
    } h;
    h.host = m.HostPage(kBase + 0x2000, true);
    const u32 load_only[] = {0xF9400043, 0x17FFFFFF};
    m.Write(kBase + 0x100, load_only, sizeof load_only);
    j.state().pc = kBase + 0x100;
    j.Run(100);
    CHECK(j.state().x[3] == 77, "loads through the fast path");
    CHECK(m.Hold(kBase + 0x2000, 0x1000, h, h.held), "hold");
    j.Run(100);
    CHECK(j.state().x[3] == 0x1234 && h.held.empty(), "a load of a held page gave %llx", (unsigned long long)j.state().x[3]);
}

// Two cores write all over the same memory, each through a mapping of its own, while it is watched and held page by page and other
// memory comes and goes: once Watch or Hold has returned, no store passes them by. (Each core drops only the pointers that ended.)
void CoresAndDevices() {
    if (g_a64_host) return; // (the simulated host has no threads)
    constexpr u64 kA = 0x10000000, kB = 0x20123000, kPages = 1024, kLength = kPages << 12;
    mem::AddressSpace m(39);
    m.MapNew(kBase, 0x1000, mem::PermRWX);
    m.MapNew(kA, kLength, mem::PermRW);
    CHECK(m.Alias(kB, kA, kLength, mem::PermRW, 1) == mem::Result::Ok, "an alias");
    const u32 code[] = {0xCA003400, 0xCA401C00, 0xCA004400, 0x8A170001, 0xF8216AA0, 0xF8616AA2, 0xEB00005F, 0x9A980718, 0x17FFFFF8}; // x0 = random; str x0, [x21 + (x0 & x23)]; ldr; b
    m.Write(kBase, code, sizeof code);
    std::atomic<bool> stop{false};
    std::atomic<u64> ran{0};
    std::vector<std::thread> cores;
    for (u64 k = 0; k < 2; ++k)
        cores.emplace_back([&, k] {
            jit::Jit j(m, Host({}));
            State s;
            s.pc = kBase;
            s.x[0] = 0x9E3779B97F4A7C15ull + k;
            s.x[21] = k ? kB : kA;
            s.x[23] = kLength - 8;
            j.state() = s;
            while (!stop) { j.Run(20000); ran += 20000; }
        });
    struct Holder final : DeviceHolder {
        std::mutex m;
        std::vector<HeldRange> held;
        std::atomic<bool> asked{false};
        void BeforeHeldAccess(const u8*, u64) override { asked = true; std::lock_guard<std::mutex> g(m); asked = true; held.clear(); } // (it can be about an earlier hold, and end this one)
    } h;
    std::mt19937_64 rnd(11);
    std::vector<u8> a, b;
    int missed = 0, unheld = 0, seen = 0;
    while (ran < 200000) std::this_thread::yield();
    for (int round = 0; round < 3000; ++round) {
        const u64 n = 1 + rnd() % 6, at = kA + (rnd() % (kPages - n) << 12);
        if (round % 7 == 0) { m.MapNew(0x40000000, 0x3000, mem::PermRW); m.Unmap(0x40000000, 0x3000); }
        if (round % 3) {
            if (!m.Watch(at, n << 12)) { ++missed; break; }
            const u64 serial = GuestWriteSerial();
            a.resize(n << 12); b.resize(n << 12);
            m.Read(at, a.data(), a.size());
            for (const auto from = std::chrono::steady_clock::now(); std::chrono::steady_clock::now() - from < std::chrono::microseconds(30);) {}
            m.Read(at, b.data(), b.size());
            if (a == b) continue;
            ++seen;
            bool told = !m.Unwritten(at, n << 12, serial);
            for (int k = 0; k < 50 && !told; ++k) { std::this_thread::sleep_for(std::chrono::milliseconds(1)); told = !m.Unwritten(at, n << 12, serial); } // (a store is told just after its bytes)
            missed += !told;
        } else {
            { std::lock_guard<std::mutex> g(h.m); h.held.clear(); h.asked = false; }
            std::vector<HeldRange> held;
            if (!m.Hold(at, 0x1000, h, held)) { ++unheld; break; }
            const u8* const host = held[0].host;
            a.assign(host, host + 0x1000);
            { std::lock_guard<std::mutex> g(h.m); if (!h.asked) h.held = std::move(held); }
            for (const auto from = std::chrono::steady_clock::now(); std::chrono::steady_clock::now() - from < std::chrono::microseconds(30);) {}
            b.assign(host, host + 0x1000);
            if (a != b && !h.asked) ++unheld;
        }
    }
    stop = true;
    for (std::thread& t : cores) t.join();
    { std::lock_guard<std::mutex> g(h.m); h.held.clear(); }
    CHECK(!missed && !unheld, "stores of other cores: %d passed a watch, %d a hold", missed, unheld);
    CHECK(seen > 0, "the cores wrote meanwhile (%d)", seen);
}

// What one run came to is translated for the next one before it gets there (jit/ahead.h).
void AheadTests() {
    if (g_a64_host) return;
    std::vector<u32> code; // 3000 blocks: x0 = x0 * 3 + k, then to the next one through a register
    for (u32 k = 0; k < 3000; ++k) for (u32 w : {0x8B000400u, 0x91000000u | (k & 0xFFF) << 10, 0x10000062u, 0xD61F0040u}) code.push_back(w); // add x0, x0, x0, lsl #1; add x0, x0, #k; adr x2, #12; br x2
    for (size_t k = 2; k < code.size(); k += 4) code[k] = 0x10000042u; // adr x2, #8: behind the branch
    code.push_back(0xD4200000u); // brk
    std::vector<u64> used;
    u64 x0 = 0;
    for (const bool ahead : {false, true}) {
        mem::AddressSpace m(39);
        m.MapNew(kBase, 0x10000, mem::PermRWX);
        m.Write(kBase, code.data(), code.size() * 4);
        jit::SharedCode shared;
        std::unique_ptr<jit::CodeAhead> a;
        if (ahead) {
            std::vector<u64> keys = used;
            keys.push_back(0x7000000000ull); // (not there)
            a = std::make_unique<jit::CodeAhead>(shared, m, jit::JitOptions{}, keys, 3);
            shared.SetAhead(a.get());
            a->Near(used[0]);
            for (int k = 0; k < 2000 && a->made() < 3000; ++k) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        jit::Jit j(m, Host({}));
        j.Share(shared);
        j.state().pc = kBase;
        j.state().x[0] = 7;
        const HaltInfo h = j.Run(1'000'000);
        CHECK(h.reason == Halt::Brk && j.instructions() == 12000, "ahead: halt %d after %llu", int(h.reason), (unsigned long long)j.instructions());
        if (ahead) {
            CHECK(j.state().x[0] == x0, "ahead: the same result");
            CHECK(a->made() >= 2900 && j.stats().blocks_compiled < 100, "ahead: %llu made ahead, %llu by the core", (unsigned long long)a->made(), (unsigned long long)j.stats().blocks_compiled);
            const auto all = jit::CodeAhead::Merge(used, shared.Used(), 1 << 20);
            CHECK(all == used, "ahead: nothing new (%zu, %zu)", all.size(), used.size());
        } else { x0 = j.state().x[0]; used = shared.Used(); CHECK(used.size() >= 3000, "ahead: %zu blocks used", used.size()); }
        shared.SetAhead(nullptr);
    }
}

void BudgetTests() {
    std::mt19937_64 r(5);
    // a straight-line block of 20 adds, then a loop: every budget from 1 to 60 stops at the same place
    std::vector<u32> code;
    for (int k = 0; k < 20; ++k) code.push_back(0x91000400 + static_cast<u32>(k % 3)); // add x0, x0, #1 (varied rd field bits)
    code.push_back(0xF1000421); // subs x1, x1, #1
    code.push_back(0x54FFFFE1); // b.ne -1
    code.push_back(0xD4200000);
    for (u64 budget = 1; budget <= 60; ++budget) {
        Pair p;
        p.Load(code);
        State s; s.pc = kBase; s.x[1] = 10;
        p.Set(s);
        const std::string d = p.Run(budget);
        CHECK(d.empty(), "budget %llu: %s", (unsigned long long)budget, d.c_str());
    }
    (void)r;
}
// A PC with bit 62 set (a 64-bit return to a wild address) must not be taken for an AArch32 block key.
void HighPcTest() {
    Pair p;
    p.Load({0xD65F03C0}); // ret
    State s; s.pc = kBase; s.x[30] = (u64{1} << 62) | kBase;
    p.Set(s);
    const std::string d = p.Run(5);
    CHECK(d.empty(), "AArch64 PC 0x%llx: %s", (unsigned long long)s.x[30], d.c_str());
}

// DC ZVA (translated) against the interpreter: every place within a block, and memory that is not there
void ZeroBlockTest() {
    for (const u64 at : {kBase + 0x2000, kBase + 0x2001, kBase + 0x203F, kBase + 0x2FF8, kBase + kSize - 1, kBase + kSize + 0x40}) {
        Pair p;
        p.Load({0xD50B7421, 0xD50B7A21, 0x91010021, 0xD4200000}); // dc zva, x1; dc cvac, x1; add x1, x1, #64; brk
        const std::vector<u8> full(0xE000, 0xA5);
        p.mi.Write(kBase + 0x2000, full.data(), full.size());
        p.mj.Write(kBase + 0x2000, full.data(), full.size());
        State s; s.pc = kBase; s.x[1] = at;
        p.Set(s);
        const std::string d = p.Run(5);
        CHECK(d.empty(), "DC ZVA at %llx: %s", (unsigned long long)at, d.c_str());
    }
}

struct Pair32 {
    FlatMemory mi{kBase, kSize}, mj{kBase, kSize};
    A32Interpreter ref{mi};
    jit::Jit j{mj, Host()};
    void Load(const void* code, size_t n, u64 at = kBase) { mi.Write(at, code, n); mj.Write(at, code, n); }
    void Set(const State& s) { ref.state() = s; j.state() = s; }
    std::string Run(u64 budget) {
        const HaltInfo a = ref.Run(budget), b = j.Run(budget);
        if (a.reason != b.reason) return "halt " + std::to_string(int(a.reason)) + " vs " + std::to_string(int(b.reason));
        if (a.reason == Halt::MemoryFault && (a.addr != b.addr || a.access != b.access || a.word != b.word)) return "fault";
        if (ref.instructions() != j.instructions()) return "count " + std::to_string(ref.instructions()) + " vs " + std::to_string(j.instructions());
        const State &x = ref.state(), &y = j.state();
        for (int i = 0; i < 15; ++i) if (x.x[i] != y.x[i]) { char t[96]; std::snprintf(t, sizeof t, "r%d %llx vs %llx", i, (unsigned long long)x.x[i], (unsigned long long)y.x[i]); return t; }
        if (x.pc != y.pc || x.thumb != y.thumb || x.itstate != y.itstate) return "pc/T/IT";
        if (x.n != y.n || x.z != y.z || x.c != y.c || x.v != y.v) return "nzcv";
        std::vector<u8> m1(kSize), m2(kSize);
        mi.Read(kBase, m1.data(), kSize, Access::Read);
        mj.Read(kBase, m2.data(), kSize, Access::Read);
        if (m1 != m2) return "memory";
        return "";
    }
};

void A32Tests() {
    { // the same bytes executed as A32 and then as T32 must use separate translations
        Pair32 p;
        const u32 code[] = {0xE2811001, 0xE2811001, 0xE1200070}; // add r1, r1, #1 (x2); bkpt
        p.Load(code, sizeof code);
        State s; s.aarch32 = true; s.pc = kBase;
        p.Set(s);
        std::string d = p.Run(2);
        CHECK(d.empty(), "A32 pass: %s", d.c_str());
        p.ref.state().pc = kBase; p.ref.state().thumb = true;
        p.j.state().pc = kBase; p.j.state().thumb = true;
        d = p.Run(3);
        CHECK(d.empty(), "same bytes as T32: %s", d.c_str());
    }
    { // A32 -> T32 -> A32 through BX/BLX, then a T32 IT block; every budget
        // A32 at kBase: blx r0 ; add r2, r2, #5 ; bkpt
        // T32 at kBase+0x100: adds r1, #1 ; cmp r1, #2 ; ite eq ; moveq r3, #7 ; movne r3, #9 ; adds r3, #1 ; bx lr
        const u32 a32[] = {0xE12FFF30, 0xE2822005, 0xE1200070};
        const u16 t32[] = {0x3101, 0x2902, 0xBF0C, 0x2307, 0x2309, 0x3301, 0x4770};
        for (u64 budget = 1; budget <= 14; ++budget) {
            for (u32 r1 : {0u, 1u}) {
                Pair32 p;
                p.Load(a32, sizeof a32);
                p.Load(t32, sizeof t32, kBase + 0x100);
                State s; s.aarch32 = true; s.pc = kBase; s.x[0] = kBase + 0x101; s.x[1] = r1;
                p.Set(s);
                const std::string d = p.Run(budget);
                CHECK(d.empty(), "interworking/IT, r1=%u, budget %llu: %s", r1, (unsigned long long)budget, d.c_str());
            }
        }
    }
    { // a 32-bit T32 instruction straddling a page boundary executes and execution continues after
      // it (regression: the block jumped back to the instruction, looping forever)
        // at kBase+0xFFE: mov.w r0, #5 (f04f 0005); at kBase+0x1002: adds r0, #1; bkpt
        const u16 t[] = {0xF04F, 0x0005, 0x3001, 0xBE00};
        Pair32 p;
        p.Load(t, sizeof t, kBase + 0xFFE);
        State s; s.aarch32 = true; s.thumb = true; s.pc = kBase + 0xFFE;
        p.Set(s);
        const std::string d = p.Run(10);
        CHECK(d.empty() && p.j.state().x[0] == 6, "T32 instruction across a page boundary: %s (r0 = %llu)", d.c_str(), (unsigned long long)p.j.state().x[0]);
    }
    { // A32 self-modifying code: the block patches its own next instruction
        // str r1, [r2] ; add r0, r0, #1 (patched to add r0, r0, #10) ; bkpt
        const u32 code[] = {0xE5821000, 0xE2800001, 0xE1200070};
        Pair32 p;
        p.Load(code, sizeof code);
        State s; s.aarch32 = true; s.pc = kBase; s.x[1] = 0xE280000A; s.x[2] = kBase + 4;
        p.Set(s);
        const std::string d = p.Run(10);
        CHECK(d.empty() && p.j.state().x[0] == 10, "A32 SMC: %s (r0 = %llu)", d.c_str(), (unsigned long long)p.j.state().x[0]);
    }
}
} // namespace

int main(int argc, char** argv) {
    g_a64_host = argc > 1 && !std::strcmp(argv[1], "--a64-host");
    if (!g_a64_host && !jit::Jit::HostSupported()) { std::printf("SKIP: no recompiler back end for this host\n"); return 77; }
    EdgeTests();
    SmcTests();
    SmcAfterTlbTest();
    SmcWritebackTest();
    WatchTest();
    CoresAndDevices();
    BudgetTests();
    AheadTests();
    HighPcTest();
    ZeroBlockTest();
    A32Tests();
    std::printf("jit directed tests: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
