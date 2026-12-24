// SPDX-License-Identifier: GPL-3.0-or-later
// Tests for the NEXUS kernel foundation (engine/nexus/kernel): result codes, handle table, SVC
// dispatch and the CPU-to-kernel boundary, HIPC message layout.
//  - guest instruction words come from LLVM's assembler (tests/encodings.inc);
//  - SVC handlers registered here are test fixtures that check the dispatch path; they are not
//    kernel functionality and are not linked into anything else.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <set>
#include <vector>

#include "cpu/a64_interp.h"
#include "kernel/cpu_bridge.h"
#include "kernel/handle_table.h"
#include "kernel/hipc.h"
#include "kernel/process.h"
#include "kernel/svc.h"

using namespace nexus;
using namespace nexus::kernel;

static int g_checks = 0, g_failed = 0;
#define CHECK(cond, ...)                                  \
    do {                                                  \
        ++g_checks;                                       \
        if (!(cond)) {                                    \
            ++g_failed;                                   \
            std::printf("FAIL %s:%d  ", __FILE__, __LINE__); \
            std::printf(__VA_ARGS__);                     \
            std::printf("\n");                            \
        }                                                 \
    } while (0)

#include "kinds.inc"
struct EncCase { const char* asm_; u32 word; Kind kind; int bits; u64 p1; int p2; };
struct ProgCase { const char* name; std::vector<u32> words; };
#include "encodings.inc"

static const ProgCase& Prog(const char* name) {
    for (const auto& p : kProgs) if (std::strcmp(p.name, name) == 0) return p;
    std::printf("missing program %s\n", name);
    std::exit(2);
}

// A test object type, so handle tests do not depend on real kernel objects.
struct TestObject final : KObject {
    static constexpr ObjectType kType = ObjectType::ReadableEvent;
    ObjectType type() const override { return kType; }
    int id = 0;
    explicit TestObject(int i) : id(i) {}
};
struct OtherObject final : KObject {
    static constexpr ObjectType kType = ObjectType::SharedMemory;
    ObjectType type() const override { return kType; }
};

static void TestResult() {
    // The raw values the switchbrew SVC page lists for these results.
    CHECK(result::InvalidHandle.raw() == 0xE401, "InvalidHandle %x", result::InvalidHandle.raw());
    CHECK(result::TimedOut.raw() == 0xEA01, "TimedOut %x", result::TimedOut.raw());
    CHECK(result::Cancelled.raw() == 0xEC01, "Cancelled");
    CHECK(result::InvalidPointer.raw() == 0xE601, "InvalidPointer");
    CHECK(result::OutOfRange.raw() == 0xEE01, "OutOfRange");
    CHECK(result::TerminationRequested.raw() == 0x7601, "TerminationRequested");
    CHECK(result::SessionClosed.raw() == 0xF601, "SessionClosed");
    CHECK(result::NotFound.raw() == 0xF201, "NotFound");
    CHECK(result::InvalidState.raw() == 0xFA01, "InvalidState");
    CHECK(result::InvalidSize.raw() == 0xCA01 && result::InvalidAddress.raw() == 0xCC01, "size/address");
    CHECK(result::InvalidMemoryRegion.raw() == 0xDC01, "InvalidMemoryRegion");
    CHECK(Result(0xE401).module() == 1 && Result(0xE401).description() == 114, "split");
    CHECK(result::Success.ok() && !result::InvalidHandle.ok(), "ok()");
}

static void TestHandles() {
    HandleTable t(8);
    std::vector<Handle> hs;
    for (int i = 0; i < 8; ++i) {
        Handle h = 0;
        CHECK(t.Add(std::make_shared<TestObject>(i), &h).ok(), "add %d", i);
        CHECK(h != kInvalidHandle && h != kCurrentThreadPseudoHandle && h != kCurrentProcessPseudoHandle && (h >> 30) == 0,
              "handle value %x", h);
        hs.push_back(h);
    }
    CHECK(std::set<Handle>(hs.begin(), hs.end()).size() == 8, "handles are distinct");
    Handle extra = 0;
    CHECK(t.Add(std::make_shared<TestObject>(99), &extra) == result::OutOfHandles, "full table");
    CHECK(t.count() == 8, "count");
    for (int i = 0; i < 8; ++i) {
        auto o = t.GetAs<TestObject>(hs[i]);
        CHECK(o && o->id == i, "lookup %d", i);
        CHECK(!t.GetAs<OtherObject>(hs[i]), "wrong type rejected");
    }
    CHECK(!t.Get(hs[0] | (1u << 30)) && !t.Get(hs[0] | (1u << 31)), "a valid handle with bit 30 or 31 set is not that handle");
    CHECK(!t.Get(kInvalidHandle) && !t.Get(kCurrentThreadPseudoHandle) && !t.Get(kCurrentProcessPseudoHandle), "0 and pseudo");
    CHECK(t.Add(nullptr, &extra) == result::InvalidHandle, "null object");

    // Close and stale handles: the slot is reused, the old handle must not reach the new object.
    std::weak_ptr<KObject> watch = t.Get(hs[3]);
    CHECK(t.Close(hs[3]).ok(), "close");
    CHECK(watch.expired(), "closing the last reference destroys the object");
    CHECK(t.Close(hs[3]) == result::InvalidHandle, "double close");
    Handle reused = 0;
    CHECK(t.Add(std::make_shared<TestObject>(42), &reused).ok(), "re-add");
    CHECK((reused & 0x7FFF) == (hs[3] & 0x7FFF) && reused != hs[3], "slot reused with a new generation (%x vs %x)", reused, hs[3]);
    CHECK(!t.Get(hs[3]), "stale handle rejected");
    CHECK(t.GetAs<TestObject>(reused)->id == 42, "new handle works");
    // Shared ownership: an object in two tables survives closing one.
    HandleTable u(4);
    auto shared = std::make_shared<TestObject>(7);
    Handle a = 0, b = 0;
    t.Close(reused);
    CHECK(t.Add(shared, &a).ok() && u.Add(shared, &b).ok(), "add to two tables");
    std::weak_ptr<TestObject> w = shared;
    shared.reset();
    t.Close(a);
    CHECK(!w.expired(), "still referenced by the other table");
    u.Clear();
    CHECK(w.expired() && u.count() == 0, "Clear drops references");
    // Out-of-range and malformed handles.
    CHECK(!t.Get(0x7FFF8000u >> 1) && !t.Get((1u << 15) | 100), "index beyond capacity");
    // Generations wrap without producing handle 0 or reusing generation 0.
    HandleTable one(1);
    std::set<Handle> seen;
    bool ok = true;
    for (int i = 0; i < 0x7FFF * 2 + 3; ++i) {
        Handle h = 0;
        ok &= one.Add(std::make_shared<TestObject>(i), &h).ok() && h != 0 && ((h >> 15) & 0x7FFF) != 0;
        if (i < 0x7FFF) ok &= seen.insert(h).second;
        ok &= one.Close(h).ok();
    }
    CHECK(ok, "generation wrap");
}

static void TestSvcNames() {
    int named = 0;
    for (u32 i = 0; i < SvcTable::kCount; ++i) {
        CHECK(SvcName(i) != nullptr, "name %x not null", i);
        if (SvcName(i) && *SvcName(i)) ++named;
    }
    // Spot checks against the switchbrew table (a misplaced entry shifts everything after it).
    CHECK(!std::strcmp(SvcName(0x01), "SetHeapSize") && !std::strcmp(SvcName(0x18), "WaitSynchronization") &&
          !std::strcmp(SvcName(0x1F), "ConnectToNamedPort") && !std::strcmp(SvcName(0x21), "SendSyncRequest") &&
          !std::strcmp(SvcName(0x29), "GetInfo") && !std::strcmp(SvcName(0x35), "SignalToAddress") &&
          !std::strcmp(SvcName(0x3C), "KernelDebug") && !std::strcmp(SvcName(0x40), "CreateSession") &&
          !std::strcmp(SvcName(0x43), "ReplyAndReceive") && !std::strcmp(SvcName(0x4F), "SetProcessActivity") &&
          !std::strcmp(SvcName(0x50), "CreateSharedMemory") && !std::strcmp(SvcName(0x5F), "FlushProcessDataCache") &&
          !std::strcmp(SvcName(0x60), "DebugActiveProcess") && !std::strcmp(SvcName(0x6F), "GetSystemInfo") &&
          !std::strcmp(SvcName(0x70), "CreatePort") && !std::strcmp(SvcName(0x7F), "CallSecureMonitor") &&
          !std::strcmp(SvcName(0x200), ""),
          "svc names");
    CHECK(named == 128 - 6 + 1, "named svc count %d", named); // 0x80 is the Switch 2's; unassigned in the table: 0x00 0x38 0x3B 0x3E 0x3F 0x6E
}

// Runs the guest program through RunSlice + SvcTable exactly as a core runner would.
static void TestCpuBridge() {
    FlatMemory mem(0x1000, 0x4000);
    const auto& p = Prog("kernel_svc");
    for (size_t i = 0; i < p.words.size(); ++i) mem.WriteValue<u32>(0x1000 + 4 * i, p.words[i]);
    cpu::Interpreter core(mem);
    u64 ticks = 1000;
    core.read_counter = [&] { return ticks += 5; };
    cpu::State ctx;
    ctx.pc = 0x1000;
    ctx.excl_valid = true; // a monitor left over from another thread must not survive a slice boundary

    SvcTable table;
    int calls = 0;
    table.Register(0x29, [&](SvcCall& c) {
        ++calls;
        CHECK(c.id() == 0x29 && c.X(0) == 5 && c.X(1) == 7, "svc arguments");
        const u64 sum = c.X(0) + c.X(1); // read inputs before writing outputs: W0 is both
        c.SetResult(result::Success);
        c.OutX(1, sum);
        return SvcStatus::Done;
    });
    table.Register(0x07, [&](SvcCall&) { return SvcStatus::ExitProcess; });

    std::vector<SvcStatus> seen;
    for (int guard = 0; guard < 10; ++guard) {
        GuestExit e = RunSlice(core, ctx, 1000);
        if (guard == 0) CHECK(!core.state().excl_valid, "monitor cleared on entry");
        if (e.event != GuestEvent::Svc) {
            CHECK(false, "unexpected %s", GuestEventName(e.event));
            break;
        }
        SvcCall call(e.halt.imm, ctx, nullptr);
        SvcStatus st = table.Dispatch(call);
        seen.push_back(st);
        if (st == SvcStatus::NotImplemented) {
            CHECK(e.halt.imm == 0x1E && !std::strcmp(SvcName(e.halt.imm), "GetSystemTick"), "unregistered svc reported: %x", e.halt.imm);
            // A real core runner stops the process here. The test steps over it to reach the exit.
            continue;
        }
        if (st != SvcStatus::Done) break;
    }
    CHECK(calls == 1 && seen.size() == 3 && seen[0] == SvcStatus::Done && seen[1] == SvcStatus::NotImplemented &&
          seen[2] == SvcStatus::ExitProcess, "svc sequence");
    CHECK(ctx.x[0] == 0 && ctx.x[1] == 12 && ctx.x[2] == 12, "outputs visible to the guest after the svc: %llu %llu",
          (unsigned long long)ctx.x[1], (unsigned long long)ctx.x[2]);
    CHECK(ctx.x[3] == 1005, "CNTVCT read through the kernel clock: %llu", (unsigned long long)ctx.x[3]);
    CHECK(ctx.pc == 0x1000 + 4 * 7, "pc after the last svc %llx", (unsigned long long)ctx.pc);

    // Slice end: the budget is respected and the context is saved.
    cpu::State loop;
    loop.pc = 0x1000;
    GuestExit e = RunSlice(core, loop, 2);
    CHECK(e.event == GuestEvent::SliceEnd && loop.pc == 0x1008 && loop.x[1] == 7, "slice end after 2 instructions");
}

static void TestClassify() {
    FlatMemory mem(0x1000, 0x4000);
    cpu::Interpreter core(mem);
    auto load = [&](const char* name) {
        const auto& p = Prog(name);
        for (size_t i = 0; i < p.words.size(); ++i) mem.WriteValue<u32>(0x1000 + 4 * i, p.words[i]);
    };
    load("kernel_faults");
    cpu::State c;
    c.pc = 0x1000;
    GuestExit e = RunSlice(core, c, 100);
    CHECK(e.event == GuestEvent::DataAbort && e.halt.addr == 0x9000 && e.halt.access == Access::Read && c.pc == 0x1004,
          "load fault: %s pc %llx", GuestEventName(e.event), (unsigned long long)c.pc);
    c.pc += 4;
    e = RunSlice(core, c, 100);
    CHECK(e.event == GuestEvent::DataAbort && e.halt.access == Access::Write, "store fault");
    c.pc += 4;
    e = RunSlice(core, c, 100);
    CHECK(e.event == GuestEvent::InstructionAbort && e.halt.addr == 0x9000 && c.pc == 0x9000,
          "fetch fault after branch: %s %llx", GuestEventName(e.event), (unsigned long long)c.pc);

    load("kernel_insn");
    c = cpu::State{};
    c.pc = 0x1000;
    e = RunSlice(core, c, 100);
    CHECK(e.event == GuestEvent::UndefinedInstruction && c.pc == 0x1000, "udf");
    c.pc += 4;
    e = RunSlice(core, c, 100);
    CHECK(e.event == GuestEvent::UndefinedInstruction && c.pc == 0x1004, "an atomic of the Switch 2's processor (LSE) is undefined on the Switch's");
    {
        const u32 word = 0x6E82C420; // FCMLA (vector): neither console's processor has it, and NEXUS says so
        FlatMemory flat(0x1000, 0x1000);
        flat.Write(0x1000, &word, 4);
        cpu::Interpreter other(flat);
        cpu::State at;
        at.pc = 0x1000;
        const GuestExit gap = RunSlice(other, at, 1);
        CHECK(gap.event == GuestEvent::NotImplementedInstruction && at.pc == 0x1000, "an instruction NEXUS does not have is a gap");
    }
    c.pc += 4;
    e = RunSlice(core, c, 100);
    CHECK(e.event == GuestEvent::Breakpoint && e.halt.imm == 0x55, "brk");
}

static void TestHipc() {
    using namespace hipc;
    // A message built by hand from the switchbrew layout table, word by word.
    std::vector<u32> w = {
        0x00121004,        // type 4 (Request), 1 X (19-16 = 1)... see below
        0x80000C05,        // 5 raw words, C mode 3 (13-10), handle descriptor (31)
        0x00000025,        // send pid, 2 copy handles (4-1 = 2), 1 move (8-5 = 1)
        0x11111111, 0x22222222,  // pid
        0xAAAA, 0xBBBB,    // copy handles
        0xCCCC,            // move handle
        // X: index 0x1C5 = 0b111_000101 -> low 6 bits 5, high 3 bits 7; address 0x71_2345_6789
        //    -> bits 38-36 = 7, bits 35-32 = 1; size 0x0100
        0x0100'0000u | (1u << 12) | (7u << 9) | (7u << 6) | 5u, 0x23456789,
        // A: size 0x3_0000_1000, address 0x45_8765_4320, mode 1
        0x00001000, 0x87654320, (5u << 28) | (3u << 24) | (4u << 2) | 1u,
        // raw data, 5 words
        0x49434653, 0x10, 0, 0, 0,
        // C: address 0x1234_5678_9ABC, size 0x80
        0x56789ABC, 0x00801234,
    };
    // header word 0: type 4, #X 1, #A 1
    w[0] = 4u | (1u << 16) | (1u << 20);
    Message m;
    CHECK(Parse(w, m) == Error::None, "parse");
    CHECK(m.type == MessageType::Request && m.send_pid && m.pid == 0x2222222211111111ull, "type/pid");
    CHECK(m.copy_handles == std::vector<u32>({0xAAAA, 0xBBBB}) && m.move_handles == std::vector<u32>({0xCCCC}), "handles");
    CHECK(m.x.size() == 1 && m.x[0].index == 0x1C5 && m.x[0].address == 0x7123456789ull && m.x[0].size == 0x100,
          "X: idx %x addr %llx", m.x[0].index, (unsigned long long)m.x[0].address);
    CHECK(m.a.size() == 1 && m.a[0].size == 0x300001000ull && m.a[0].address == 0x4587654320ull && m.a[0].mode == 1,
          "A: size %llx addr %llx", (unsigned long long)m.a[0].size, (unsigned long long)m.a[0].address);
    CHECK(m.raw_offset == 13 && m.raw.size() == 5 && m.raw[0] == 0x49434653, "raw at %u", m.raw_offset);
    CHECK(m.c_mode == 3 && m.c.size() == 1 && m.c[0].address == 0x123456789ABCull && m.c[0].size == 0x80, "C");
    std::vector<u32> back(64, 0xDEADBEEF);
    u32 used = 0;
    CHECK(Build(m, back, &used) == Error::None && used == w.size() && std::equal(w.begin(), w.end(), back.begin()), "rebuild is identical");

    // Truncation at every length.
    bool all = true;
    for (size_t n = 0; n < w.size(); ++n) {
        Message t;
        all &= Parse(std::span<const u32>(w.data(), n), t) == Error::Truncated;
    }
    CHECK(all, "every truncated prefix is rejected");
    CHECK(ReceiveDescriptorCount(0) == 0 && ReceiveDescriptorCount(1) == 0 && ReceiveDescriptorCount(2) == 1 &&
          ReceiveDescriptorCount(3) == 1 && ReceiveDescriptorCount(15) == 13, "C counts");

    // Random round trips.
    std::mt19937_64 r(5);
    int fails = 0;
    for (int it = 0; it < 20000; ++it) {
        Message a;
        a.type = static_cast<MessageType>(r() % 8);
        a.send_pid = r() & 1;
        a.pid = a.send_pid ? r() : 0;
        for (u64 i = 0, n = r() % 4; i < n; ++i) a.copy_handles.push_back(static_cast<u32>(r()));
        for (u64 i = 0, n = r() % 3; i < n; ++i) a.move_handles.push_back(static_cast<u32>(r()));
        a.has_handle_desc = a.send_pid || !a.copy_handles.empty() || !a.move_handles.empty() || (r() & 1);
        for (u64 i = 0, n = r() % 4; i < n; ++i) a.x.push_back({r() & ((1ull << 39) - 1), static_cast<u16>(r()), static_cast<u16>(r() & 0x1FF)});
        for (auto* l : {&a.a, &a.b, &a.w})
            for (u64 i = 0, n = r() % 3; i < n; ++i) {
                u8 mode = static_cast<u8>(r() % 3);
                l->push_back({r() & ((1ull << 39) - 1), r() & ((1ull << 36) - 1), static_cast<u8>(mode == 2 ? 3 : mode)});
            }
        for (u64 i = 0, n = r() % 12; i < n; ++i) a.raw.push_back(static_cast<u32>(r()));
        a.c_mode = static_cast<u32>(r() % 6);
        for (u32 i = 0; i < ReceiveDescriptorCount(a.c_mode); ++i) a.c.push_back({r() & ((1ull << 48) - 1), static_cast<u16>(r())});
        std::vector<u32> buf(64);
        u32 n = 0;
        if (Build(a, buf, &n) != Error::None) { ++fails; continue; }
        Message b;
        if (Parse(std::span<const u32>(buf.data(), n), b) != Error::None) { ++fails; continue; }
        bool same = a.type == b.type && a.has_handle_desc == b.has_handle_desc && a.send_pid == b.send_pid && a.pid == b.pid &&
                    a.copy_handles == b.copy_handles && a.move_handles == b.move_handles && a.raw == b.raw &&
                    a.c_mode == b.c_mode && a.raw_offset == b.raw_offset && a.x.size() == b.x.size() &&
                    a.a.size() == b.a.size() && a.b.size() == b.b.size() && a.w.size() == b.w.size() && a.c.size() == b.c.size();
        for (size_t i = 0; same && i < a.x.size(); ++i)
            same = a.x[i].address == b.x[i].address && a.x[i].size == b.x[i].size && a.x[i].index == b.x[i].index;
        for (auto [la, lb] : {std::pair{&a.a, &b.a}, std::pair{&a.b, &b.b}, std::pair{&a.w, &b.w}})
            for (size_t i = 0; same && i < la->size(); ++i)
                same = (*la)[i].address == (*lb)[i].address && (*la)[i].size == (*lb)[i].size && (*la)[i].mode == (*lb)[i].mode;
        for (size_t i = 0; same && i < a.c.size(); ++i) same = a.c[i].address == b.c[i].address && a.c[i].size == b.c[i].size;
        if (!same) ++fails;
    }
    CHECK(fails == 0, "random round trips: %d failures", fails);

    // Fields that cannot be represented are refused rather than truncated.
    Message big;
    big.x.push_back({1ull << 39, 0, 0});
    std::vector<u32> buf(64);
    u32 n = 0;
    CHECK(Build(big, buf, &n) == Error::FieldTooLarge, "X address beyond 39 bits");
    Message mism;
    mism.c_mode = 4;
    CHECK(Build(mism, buf, &n) == Error::CountMismatch, "C count must match the mode");
    Message toolong;
    toolong.raw.resize(70);
    CHECK(Build(toolong, buf, &n) == Error::Truncated, "does not fit the buffer");
}

static void TestProcessShape() {
    // The process object ties the existing memory manager and handle table together; this checks
    // only that the pieces compose (no process creation logic exists yet).
    auto p = std::make_shared<Process>();
    p->memory = std::make_shared<mem::AddressSpace>(39);
    CHECK(p->memory->address_bits() == 39 && p->handles.capacity() == HandleTable::kMaxCapacity, "process shape");
    auto t = std::make_shared<Thread>();
    t->owner = p;
    Handle h = 0;
    CHECK(p->handles.Add(t, &h).ok() && p->handles.GetAs<Thread>(h) == t && !p->handles.GetAs<Process>(h), "thread handle");
    CHECK(!t->IsSignaled(), "running thread not signaled");
    t->state = ThreadState::Terminated;
    CHECK(t->IsSignaled(), "terminated thread signaled");
}

int main() {
    TestResult();
    TestHandles();
    TestSvcNames();
    TestCpuBridge();
    TestClassify();
    TestHipc();
    TestProcessShape();
    std::printf("%d checks, %d failed\n", g_checks, g_failed);
    return g_failed ? 1 : 0;
}
