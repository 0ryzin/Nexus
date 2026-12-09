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
        CHECK(h.reason == Halt::Svc && h.imm == 9 && m.s.thumb && m.X(0) == 42 && m.s.pc == 0x1008, "blx imm switches to Thumb (%s, pc %llx)", h.what, (unsigned long long)m.s.pc); }
    // ---- T32 ----
    {   M m("t_basic"); auto h = m.Run();
        CHECK(h.reason == Halt::Svc && h.imm == 10 && m.s.thumb && m.s.pc == 0x102e, "t_basic svc %d %s pc %llx", (int)h.reason, h.what, (unsigned long long)m.s.pc);
        CHECK(m.X(2) == 8 && m.X(3) == 0xFFFFFFFE, "16-bit adds/subs %x %x", m.X(2), m.X(3));
        CHECK(m.X(4) == 1 && m.X(5) == 0, "ite gt / itt eq %u %u", m.X(4), m.X(5));
        CHECK(m.X(6) == 80 && m.X(7) == 0xFFFFFFFC && m.X(0) == 15, "lsls/mvns/muls %u %x %u", m.X(6), m.X(7), m.X(0));
        CHECK(m.X(8) == 76, "high-register mov/add %u", m.X(8));
        CHECK(m.X(9) == 0xFFFFFFFE && m.s.n && !m.s.z && m.s.c, "rsbs.w / asrs.w and flags %x n%d z%d c%d", m.X(9), m.s.n, m.s.z, m.s.c);
        CHECK(m.s.itstate == 0, "ITSTATE cleared %x", m.s.itstate); }
    {   M m("t_wide"); auto h = m.Run();
        CHECK(h.reason == Halt::Svc && h.imm == 11, "t_wide svc %d %s", (int)h.reason, h.what);
        CHECK(m.X(0) == 0xABCD1234 && m.X(1) == 0xFF00FF00, "movw/movt, modified immediate %x %x", m.X(0), m.X(1));
        CHECK(m.X(2) == 0xAB001200 && m.X(3) == 0xFFFFFF00, "and.w / orn %x %x", m.X(2), m.X(3));
        CHECK(m.X(4) == 0x12 && m.X(5) == 0xFFFFFFFA && m.X(6) == 0x340, "ubfx/sbfx/bfi %x %x %x", m.X(4), m.X(5), m.X(6));
        CHECK(m.X(7) == 0x3412CDAB && m.X(8) == 0, "rev/clz %x %u", m.X(7), m.X(8));
        CHECK(m.X(9) == 0x0367369C, "add.w shifted register %x", m.X(9));
        CHECK(m.X(10) == 0xFFFFFFFE && m.X(12) == 0x39445B66, "sdiv/udiv %x %x", m.X(10), m.X(12)); }
    {   M m("t_mul"); auto h = m.Run();
        CHECK(h.reason == Halt::Svc && h.imm == 12, "t_mul svc %d %s", (int)h.reason, h.what);
        CHECK(m.X(2) == 0xFFFFFFF2 && m.X(3) == 6, "umull %x %x", m.X(2), m.X(3));
        CHECK(m.X(4) == 0xFFFFFFF2 && m.X(5) == 0xFFFFFFFF, "smull %x %x", m.X(4), m.X(5));
        CHECK(m.X(6) == 0xFFFFFFCD && m.X(7) == 0xFFFFFFF2, "mls/smulbb %x %x", m.X(6), m.X(7));
        CHECK(m.X(8) == 0 && m.X(9) == 7 && m.s.q, "usat/ssat and Q %u %u q%d", m.X(8), m.X(9), m.s.q);
        CHECK(m.X(10) == 0xFE && m.X(11) == 0xFFFFFFFE && m.X(12) == 14, "uxtb/sxth/qadd %x %x %u", m.X(10), m.X(11), m.X(12)); }
    {   M m("t_mem"); auto h = m.Run();
        CHECK(h.reason == Halt::Svc && h.imm == 13 && !m.s.thumb && m.s.pc == 0x105c, "t_mem ends in ARM state via blx imm %d %s thumb%d pc %llx", (int)h.reason, h.what, m.s.thumb, (unsigned long long)m.s.pc);
        CHECK(m.X(1) == 0xDEADBEEF && m.X(13) == 0x3000, "ldr literal / sp %x %x", m.X(1), m.X(13));
        CHECK(m.X(2) == 1 && m.X(3) == 2 && m.X(0) == 0x2000, "strd pre-index wb / ldrd post-index %u %u %x", m.X(2), m.X(3), m.X(0));
        CHECK(m.X(8) == 1 && m.X(9) == 2 && m.X(10) == 1, "stm!/ldmdb! %u %u %u", m.X(8), m.X(9), m.X(10));
        CHECK(m.X(11) == 0xDE && m.X(12) == 0xFFFFDEAD, "ldrb.w / ldrsh.w %x %x", m.X(11), m.X(12));
        CHECK(m.X(5) == 12, "tbb case 2 %u", m.X(5));
        CHECK(m.X(7) == 2 && m.X(6) == 6, "push/pop, cbnz taken, bl + bx lr %u %u", m.X(7), m.X(6));
        CHECK(m.X(14) == 0x1051, "blx imm return address keeps Thumb bit %x", m.X(14)); }
    {   M m("t_itcond"); auto h = m.Run();
        CHECK(h.reason == Halt::Svc && h.imm == 14, "t_itcond svc %d %s", (int)h.reason, h.what);
        CHECK(m.X(4) == 0, "strne skipped (condition failed in IT) %x", m.X(4));
        CHECK(m.X(3) == 2, "itete else-slots %u", m.X(3));
        CHECK(m.X(1) == 0x101 && m.X(5) == 0x101, "32-bit addeq in IT, 16-bit add in IT keeps flags %x %x", m.X(1), m.X(5));
        CHECK(!m.s.z && m.s.itstate == 0, "adds outside IT sets flags z%d it%x", m.s.z, m.s.itstate); }
    {   M m("t_mem2"); auto h = m.Run();
        CHECK(h.reason == Halt::Svc && h.imm == 15, "t_mem2 svc %d %s", (int)h.reason, h.what);
        CHECK(m.X(3) == 0x56781234 && m.X(4) == 7, "strd/ldrd with a 10-bit offset %x %x", m.X(3), m.X(4));
        CHECK(m.X(5) == 0x1234 && m.X(6) == 0x56, "strh.w/ldrh.w imm12, ldrsb.w %x %x", m.X(5), m.X(6));
        CHECK(m.X(8) == 0 && m.X(9) == 0 && m.X(10) == 7, "ldrex/strex with offset %x %u %u", m.X(8), m.X(9), m.X(10));
        CHECK(m.X(11) == 0x56 && m.X(12) == 0x1234, "strt/ldrbt/ldrht %x %x", m.X(11), m.X(12)); }
    {   M m("t_branch"); auto h = m.Run();
        CHECK(h.reason == Halt::Svc && h.imm == 16 && m.s.thumb, "t_branch svc %d %s", (int)h.reason, h.what);
        CHECK(m.X(0) == 6, "b<c> loop, beq.w, b.w %u", m.X(0));
        CHECK(m.X(3) == 11, "tbh case 1 %u", m.X(3));
        CHECK(m.X(5) == 112, "blx reg to ARM, bx lr back; blx reg to Thumb, pop {pc} back %u", m.X(5));
        CHECK(m.X(13) == 0x3000, "sp balanced %x", m.X(13)); }
    // ---- VFP ----
    for (const char* prog : {"vfp_xfer", "t_vfp"}) {
        M m(prog);
        m.s.tpidrro_el0 = 0xABCD0000;
        const bool t = prog[0] == 't';
        auto h = m.Run();
        CHECK(h.reason == Halt::Svc && h.imm == (t ? 22u : 20u), "%s svc %d %s", prog, (int)h.reason, h.what);
        if (!t) CHECK(m.X(1) == 0x40600000 && m.X(2) == 0x40600000, "vmov core<->S, vadd, vstr/vldr %x %x", m.X(1), m.X(2));
        CHECK(m.X(3 + 0 * t) == (t ? 0xABCD0000u : 0x40600000u) && m.X(4) == 0x40600000, "%s vmov r,r,d1 / mrc TPIDRURO %x %x", prog, m.X(3), m.X(4));
        CHECK(m.X(6) == 0x2000 && m.X(7) == 0x78 && m.X(8) == 0x5678, "%s vmov d,r,r and lane reads %x %x %x", prog, m.X(6), m.X(7), m.X(8));
        CHECK(m.X(10) == 0x78787878 && m.X(11) == 0x78787878, "%s vdup.8 %x %x", prog, m.X(10), m.X(11));
        CHECK(m.X(12) == 1 && m.s.n && !m.s.z && !m.s.c && !m.s.v, "%s vcmp + vmrs APSR_nzcv %u", prog, m.X(12));
        CHECK(m.X(0) == 0x80000000, "%s vmrs fpscr %x", prog, m.X(0));
        if (t) CHECK(m.X(1) == 0x40000000 && m.X(2) == 2, "t_vfp vselgt / vcvta (1.5 -> 2) %x %u", m.X(1), m.X(2));
    }
    {   M m("vfp_mem"); auto h = m.Run();
        CHECK(h.reason == Halt::Svc && h.imm == 21, "vfp_mem svc %d %s", (int)h.reason, h.what);
        CHECK(m.X(12) == 0 && m.X(14) == 0xC0000000 && m.X(13) == 0x3000, "vpush/vpop %x %x sp %x", m.X(12), m.X(14), m.X(13));
        CHECK(m.X(0) == 0 && m.X(1) == 0x3FF00000 && m.X(2) == 0 && m.X(3) == 0xC0000000, "vstmia! d / vldmdb! s %x %x %x %x", m.X(0), m.X(1), m.X(2), m.X(3));
        CHECK(m.X(9) == 0x2000, "vldmdb writeback %x", m.X(9));
        CHECK(m.X(4) == 0 && m.X(5) == 0x40080000, "vldr literal %x %x", m.X(4), m.X(5));
        CHECK(m.X(7) == 160 && m.X(8) == 0xBF800000, "16-bit fixed point vcvt %u %x", m.X(7), m.X(8));
        CHECK(m.X(11) == 0x03000000 && m.s.fpcr == 0x03000000, "vmsr/vmrs fpscr %x %x", m.X(11), m.s.fpcr); }
    // ---- Advanced SIMD loads/stores and the AArch32 (non-fused) VRECPS/VRSQRTS ----
    for (const char* prog : {"neon_mem", "t_neon"}) {
        M m(prog);
        auto D = [](M& mm, unsigned k) { return mm.s.vreg[k >> 1][k & 1]; };
        auto h = m.Run();
        CHECK(h.reason == Halt::Svc && h.imm == (prog[0] == 't' ? 24u : 23u), "%s svc %d %s", prog, (int)h.reason, h.what);
        CHECK(D(m, 4) == 0x0e0c0a0806040200ull, "%s d4 %016llx", prog, (unsigned long long)D(m, 4));
        CHECK(D(m, 5) == 0x0f0d0b0907050301ull, "%s d5 %016llx", prog, (unsigned long long)D(m, 5));
        CHECK(D(m, 8) == 0x1918111009080100ull, "%s d8 %016llx", prog, (unsigned long long)D(m, 8));
        CHECK(D(m, 9) == 0x1b1a13120b0a0302ull, "%s d9 %016llx", prog, (unsigned long long)D(m, 9));
        CHECK(D(m, 10) == 0x1d1c15140d0c0504ull, "%s d10 %016llx", prog, (unsigned long long)D(m, 10));
        CHECK(D(m, 11) == 0x1f1e17160f0e0706ull, "%s d11 %016llx", prog, (unsigned long long)D(m, 11));
        CHECK(D(m, 12) == 0x03020100ffffffffull, "%s d12 %016llx", prog, (unsigned long long)D(m, 12));
        CHECK(D(m, 13) == 0x0100010001000100ull, "%s d13 %016llx", prog, (unsigned long long)D(m, 13));
        CHECK(D(m, 16) == 0x15120f0c09060300ull, "%s d16 %016llx", prog, (unsigned long long)D(m, 16));
        CHECK(D(m, 17) == 0x1613100d0a070401ull, "%s d17 %016llx", prog, (unsigned long long)D(m, 17));
        CHECK(D(m, 18) == 0x1714110e0b080502ull, "%s d18 %016llx", prog, (unsigned long long)D(m, 18));
        CHECK(D(m, 20) == 0x1911090118100800ull, "%s d20 %016llx", prog, (unsigned long long)D(m, 20));
        CHECK(D(m, 22) == 0x3f80000040000000ull, "%s d22 %016llx", prog, (unsigned long long)D(m, 22));
        CHECK(D(m, 25) == 0x3f8000003fc00000ull, "%s d25 %016llx", prog, (unsigned long long)D(m, 25));
        CHECK(m.X(0) == 0x2020, "%s vst1 writeback %x", prog, m.X(0));
    }
    std::printf("a32 programs: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
