// SPDX-License-Identifier: GPL-3.0-or-later
// A32 programs (assembled by LLVM, tests/a32_programs.inc) run on the A32 interpreter: memory
// access forms, block transfers, calls and interworking, exclusives and acquire/release, CP15 EL0
// registers, faults. Expected values are worked out by hand from the program text.
#include <cstdio>
#include <cstring>
#include <vector>

#include "cpu/a32_interp.h"

using namespace nexus;
using namespace nexus::cpu;

struct A32Prog { const char* name; std::vector<u32> words; };
#include "a32_programs.inc"

static int g_checks, g_fail;
#define CHECK(c, ...) do { ++g_checks; if (!(c)) { ++g_fail; std::printf("FAIL %s:%d ", __FILE__, __LINE__); std::printf(__VA_ARGS__); std::printf("\n"); } } while (0)

struct M {
    FlatMemory mem{0x1000, 0x8000};
    A32Interpreter cpu{mem};
    State& s = cpu.state();
    explicit M(const char* name) {
        for (const auto& p : kA32Progs)
            if (!std::strcmp(p.name, name))
                for (size_t i = 0; i < p.words.size(); ++i) mem.WriteValue<u32>(0x1000 + 4 * i, p.words[i]);
        s.pc = 0x1000;
    }
    HaltInfo Run() { return cpu.Run(10000); }
    u32 X(int r) const { return static_cast<u32>(s.x[r]); }
};

int main() {
    {   M m("loadstore"); auto h = m.Run();
        CHECK(h.reason == Halt::Svc && h.imm == 1, "loadstore svc: %d %s", (int)h.reason, h.what);
        CHECK(m.X(2) == 0x56 && m.X(3) == 0x1234 && m.X(4) == 0x12, "ldrb/ldrh/ldrsb %x %x %x", m.X(2), m.X(3), m.X(4));
        CHECK(m.X(6) == 0xFFFFFFFF, "ldrsh of 0xffff %x", m.X(6));
        CHECK(m.X(7) == 0x12345678 && m.X(9) == 0x2000, "pre-index writeback then post-index back %x %x", m.X(7), m.X(9));
        CHECK(m.X(8) == 0x12345678, "register offset with lsl #2 %x", m.X(8));
        CHECK(m.X(0) == 0x12345678 && m.X(1) == 0, "ldrd %x %x", m.X(0), m.X(1)); }
    {   M m("block"); auto h = m.Run();
        CHECK(h.reason == Halt::Svc && h.imm == 2, "block svc");
        CHECK(m.X(4) == 1 && m.X(5) == 2 && m.X(6) == 3 && m.X(7) == 4 && m.s.x[13] == 0x3000, "push/pop %u %u %u %u sp %llx", m.X(4), m.X(5), m.X(6), m.X(7), (unsigned long long)m.s.x[13]);
        CHECK(m.X(9) == 0x2008, "stmia! then stmdb! %x", m.X(9));
        CHECK(m.X(10) == 2 && m.X(11) == 4, "ldmib %u %u", m.X(10), m.X(11));
        CHECK(m.X(12) == 4, "ldmda %u", m.X(12)); }
    {   M m("calls"); auto h = m.Run();
        CHECK(h.reason == Halt::Svc && h.imm == 3 && m.X(0) == 55 + 100 + 1000, "loop, bl/bx, blx register: %u", m.X(0));
        CHECK(!m.s.thumb, "still in ARM state"); }
    {   M m("ldmpc"); auto h = m.Run();
        CHECK(h.reason == Halt::Svc && h.imm == 4 && m.X(1) == 7, "pop {pc} branches: %u", m.X(1)); }
    {   M m("exclusive"); auto h = m.Run();
        CHECK(h.reason == Halt::Svc && h.imm == 5, "exclusive svc %d %s", (int)h.reason, h.what);
        CHECK(m.X(3) == 0 && m.X(4) == 1 && m.X(5) == 6, "strex succeeds once %u %u %u", m.X(3), m.X(4), m.X(5));
        CHECK(m.X(8) == 0 && m.X(10) == 0 && m.X(11) == 9, "ldrexd/strexd %u %u %u", m.X(8), m.X(10), m.X(11));
        CHECK(m.X(12) == 1, "stlex fails after clrex %u", m.X(12));
        CHECK(m.X(1) == 9, "stl / lda %u", m.X(1)); }
    {   M m("sysregs"); m.s.tpidrro_el0 = 0xCAFE0000; m.s.tpidr_el0 = 0x1111;
        u64 counter = 0x123456789ull; m.cpu.read_counter = [&] { return counter; };
        auto h = m.Run();
        CHECK(h.reason == Halt::Svc && h.imm == 6, "sysregs svc");
        CHECK(m.X(0) == 0xCAFE0000 && m.X(1) == 0x1111 && m.X(3) == 0xBEEF && m.s.tpidr_el0 == 0xBEEF, "TPIDRURO/TPIDRURW %x %x %x", m.X(0), m.X(1), m.X(3));
        CHECK(m.X(4) == 0x23456789 && m.X(5) == 1, "CNTVCT via MRRC %x %x", m.X(4), m.X(5));
        CHECK(m.X(6) == 19200000, "CNTFRQ %u", m.X(6)); }
    {   M m("faults"); auto h = m.Run();
        CHECK(h.reason == Halt::MemoryFault && h.addr == 0x9000 && h.access == Access::Read && m.s.pc == 0x1004, "load fault %d %llx", (int)h.reason, (unsigned long long)h.addr);
        m.s.pc += 4; h = m.Run();
        CHECK(h.reason == Halt::MemoryFault && h.fault == MemFault::Alignment && h.addr == 0x2002, "ldrd alignment fault %d", (int)h.fault);
        m.s.pc += 4; h = m.Run();
        CHECK(h.reason == Halt::Brk && h.imm == 0x12, "bkpt");
        m.s.pc += 4; h = m.Run();
        CHECK(h.reason == Halt::Undefined, "udf"); }
    {   M m("thumbswitch"); auto h = m.Run();
        CHECK(m.s.thumb && m.s.pc == 0x1004 && h.reason == Halt::Unsupported, "blx imm switches to Thumb at %llx (%s)", (unsigned long long)m.s.pc, h.what); }
    std::printf("a32 programs: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
