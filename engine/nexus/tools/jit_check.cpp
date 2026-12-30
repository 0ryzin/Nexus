// SPDX-License-Identifier: GPL-3.0-or-later
// Differential test of the NEXUS recompiler against the reference interpreter. Random AArch64
// programs (decoder-validated random instructions of every integer/branch/load-store class, plus
// in-range branches and loops) run on cpu::Interpreter and on jit::Jit from identical random
// states; the halt (reason, address, fault, access, word, mnemonic), the complete State, the
// instruction count and all of memory must be identical. Each program is run with the optimising
// pipeline, without the IR passes, and with interpreter-only blocks (to isolate failures).
// With --a32 / --t32 the programs are random A32 / T32 code (classifier-validated instructions of
// every class, in-range branches, IT blocks, interworking returns) checked against
// cpu::A32Interpreter in the same way. NEXUS_JIT_CHECK_HALTS=1 prints the reference halt of every
// program (to see what ends them).
// With --a64-host the ARM64 back end's code runs in a simulated ARM64 host (a64_host_sim.h).
// With --simd the programs are floating-point and SIMD instructions only, on registers full of the values that
// matter: NaNs of every kind, infinities, zeros, subnormals, the integers' limits.
//   jit_check [--a64-host] [--a32|--t32|--a32-fp|--t32-fp|--simd] [programs] [seed] [-v [only-this-program]]
#if defined(__linux__)
#include <csignal>
#include <dlfcn.h>
#include <ucontext.h>
#endif
#include <cstdio>
#include <cstdlib>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <random>
#include <string>

#include "cpu/a32_interp.h"
#include "a64_host_sim.h"
#include "cpu/a64_decode.h"
#include "jit/jit.h"

using namespace nexus;
using namespace nexus::cpu;

namespace {
constexpr u64 kBase = 0x10000, kSize = 0x10000, kData = 0x18000; // code at kBase, data in the top half
constexpr unsigned kProgLen = 48;

bool Wanted(Op op) {
    switch (op) {
    case Op::PcRel: case Op::AddSubImm: case Op::LogicalImm: case Op::MoveWide: case Op::Bitfield: case Op::Extract:
    case Op::LogicalShift: case Op::AddSubShift: case Op::AddSubExt: case Op::AddSubCarry: case Op::CondCompare:
    case Op::CondSelect: case Op::DataProc1: case Op::DataProc2: case Op::DataProc3: case Op::LoadStoreImm:
    case Op::LoadStoreReg: case Op::LoadStorePair: case Op::LoadLiteral: case Op::LoadStoreExcl: case Op::Hint:
    case Op::Barrier: case Op::Mrs: case Op::Msr: case Op::FpData2: case Op::FpCompare: case Op::Simd: case Op::VecLdSt: case Op::Undefined:
        return true;
    default: return false;
    }
}

u32 RandomInst(std::mt19937_64& r, unsigned pos) {
    const unsigned k = r() % 100;
    const i32 fwd = static_cast<i32>(1 + r() % 6), back = -static_cast<i32>(1 + r() % 4);
    const i32 off = (r() % 4 == 0 && pos > 4) ? back : fwd; // mostly forward; some short loops
    if (k < 4) return 0x54000000u | ((static_cast<u32>(off) & 0x7FFFF) << 5) | static_cast<u32>(r() % 16);          // B.cond
    if (k < 7) return (static_cast<u32>(r() & 1) << 31) | 0x34000000u | (static_cast<u32>(r() & 1) << 24) | ((static_cast<u32>(off) & 0x7FFFF) << 5) | static_cast<u32>(r() % 31); // CBZ/CBNZ
    if (k < 9) { const u32 bit = static_cast<u32>(r() % 64); return ((bit >> 5) << 31) | 0x36000000u | (static_cast<u32>(r() & 1) << 24) | ((bit & 31) << 19) | ((static_cast<u32>(off) & 0x3FFF) << 5) | static_cast<u32>(r() % 31); } // TBZ/TBNZ
    if (k < 11) return (static_cast<u32>(r() & 1) << 31) | 0x14000000u | (static_cast<u32>(fwd) & 0x3FFFFFF); // B/BL forward
    if (k < 12) return 0xD65F03C0u; // RET (x30)
    if (r() % 12 == 0) { // atomics of one step, mostly at SP; CRC32
        const auto reg = [&] { return static_cast<u32>(r() % 32); };
        const u32 at = r() % 8 ? 31u : reg(), size = static_cast<u32>(r() % 4) << 30;
        switch (r() % 4) {
        case 0: return size | 0x08A07C00u | (r() & 1) << 22 | (r() & 1) << 15 | reg() << 16 | at << 5 | reg();
        case 1: { const u32 sz = static_cast<u32>(r() % 4); return (sz == 3 ? 1u << 31 : 0u) | 0x1AC04000u | reg() << 16 | static_cast<u32>(r() & 1) << 12 | sz << 10 | reg() << 5 | reg(); }
        default: return size | 0x38200000u | static_cast<u32>(r() % 4) << 22 | reg() << 16 | static_cast<u32>(r() % 9) << 12 | at << 5 | reg();
        }
    }
    if (r() % 12 == 0) { // LD(A)XR, ST(L)XR, LDAR, STLR at SP, two sizes only: so that pairs meet
        static const u32 forms[] = {0x085F7C00, 0x085FFC00, 0x08007C00, 0x0800FC00, 0x08007C00, 0x0800FC00, 0x08DFFC00, 0x089FFC00};
        const u32 f = forms[r() % 8], st = f == 0x08007C00 || f == 0x0800FC00 ? static_cast<u32>(r() % 30) << 16 : 0;
        return f | (r() % 4 ? 3u : static_cast<u32>(r() % 4)) << 30 | st | 31u << 5 | static_cast<u32>(r() % 31);
    }
    for (;;) {
        u32 w = static_cast<u32>(r());
        if (r() % 16 == 0) w = (w & 0x41FFFFFF) | 0x0C000000u; // (structures are a small part of the encodings)
        const Inst i = Decode(w);
        if (!Wanted(i.op)) continue;
        if (i.op == Op::Undefined && r() % 20) continue; // a few undefined encodings, to test that halt path
        if ((i.op == Op::FpData2 || i.op == Op::FpCompare || i.op == Op::Simd || i.op == Op::Mrs || i.op == Op::Msr) && r() % 3) continue;
        // most loads/stores use SP (kept inside the data window) as the base, so programs run deep
        // instead of faulting on their first random address; the rest keep their random base
        const bool ldst = i.op == Op::LoadStoreImm || i.op == Op::LoadStoreReg || i.op == Op::LoadStorePair || i.op == Op::LoadStoreExcl || i.op == Op::VecLdSt;
        if (ldst && r() % 4) {
            const u32 w2 = (w & ~(31u << 5)) | (31u << 5);
            if (Decode(w2).op == i.op) return w2;
        }
        return w;
    }
}

// A crash of generated code says where: the signal, the host instruction, the program under test.
struct Running { int program = -1, mode = -1; } g_running;
#if defined(__linux__)
void Crashed(int sig, siginfo_t* info, void* context) {
    const auto* uc = static_cast<const ucontext_t*>(context);
#if defined(__aarch64__)
    const u64 pc = uc->uc_mcontext.pc, lr = uc->uc_mcontext.regs[30];
#elif defined(__x86_64__)
    const u64 pc = static_cast<u64>(uc->uc_mcontext.gregs[REG_RIP]), lr = 0;
#else
    const u64 pc = 0, lr = 0;
#endif
    Dl_info at{};
    dladdr(reinterpret_cast<void*>(pc), &at);
    std::printf("CRASH signal %d code %d address %p, host pc %llx (%s+%llx) lr %llx, program %d mode %d\n", sig, info->si_code, info->si_addr, (unsigned long long)pc,
                at.dli_sname ? at.dli_sname : at.dli_fname ? "?" : "generated code", (unsigned long long)(pc - reinterpret_cast<u64>(at.dli_saddr ? at.dli_saddr : at.dli_fbase)), (unsigned long long)lr, g_running.program, g_running.mode);
    if (sig != SIGSEGV || info->si_addr != reinterpret_cast<void*>(pc)) { // (the instruction itself can be read)
        std::printf("host words before and at it:");
        for (int k = -6; k <= 1; ++k) { u32 w; std::memcpy(&w, reinterpret_cast<const u8*>(pc) + 4 * k, 4); std::printf(" %08x", w); }
        std::printf("\n");
    }
#if defined(__aarch64__)
    for (int k = 0; k < 31; ++k) std::printf("x%d %llx ", k, (unsigned long long)uc->uc_mcontext.regs[k]);
    std::printf("sp %llx\n", (unsigned long long)uc->uc_mcontext.sp);
#endif
    std::fflush(stdout);
    std::_Exit(3);
}
void WatchForCrashes() {
    struct sigaction a{};
    a.sa_sigaction = Crashed;
    a.sa_flags = SA_SIGINFO;
    for (int s : {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGTRAP}) sigaction(s, &a, nullptr);
}
#else
void WatchForCrashes() {}
#endif

bool g_simd = false; // --simd
u32 RandomSimd(std::mt19937_64& r) {
    if (r() % 16 == 0) { // FRINTA, and conversions to and from fixed point, which chance would seldom choose
        const u32 rest = static_cast<u32>(r() % 1024), type = static_cast<u32>(r() & 1) << 22;
        if (r() % 3 == 0) return r() & 1 ? 0x1E264000u | type | rest : 0x2E218800u | type | (type ? 1u : static_cast<u32>(r() & 1)) << 30 | rest;
        static const u32 forms[] = {0x1E180000, 0x1E190000, 0x1E020000, 0x1E030000};
        const u32 sf = static_cast<u32>(r() & 1), scale = sf ? static_cast<u32>(r() % 64) : 32 + static_cast<u32>(r() % 32);
        return sf << 31 | forms[r() % 4] | type | scale << 10 | rest;
    }
    for (;;) {
        u32 w = static_cast<u32>(r()) | 7u << 25; // (bit 28: scalar or vector)
        if (r() % 16 == 0) { w = (w & 0x41FFFFFF) | 0x0C000000u | 31u << 5; if (Decode(w).op == Op::VecLdSt) return w; continue; }
        const Inst i = Decode(w);
        switch (i.op) {
        case Op::FpData1: case Op::FpCompare: case Op::FpImm: case Op::FpCondCmp: case Op::FpData2: case Op::FpCondSel: case Op::FpData3: case Op::FpConv:
            if (i.ftype == 3 && !(i.op == Op::FpData1 && (i.opc == 4 || i.opc == 5))) continue; // half precision: undefined
            return w;
        case Op::Simd: return w;
        default: continue;
        }
    }
}
// 64 bits of lanes that matter, as two singles or a double, or small integers, or anything.
u64 RandomLanes(std::mt19937_64& r) {
    static const u32 s[] = {0, 0x80000000, 0x3F800000, 0xBF800000, 0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00001, 0x7F800001, 0xFFA00000, 1, 0x80000001, 0x007FFFFF, 0x00800000,
                            0x7F7FFFFF, 0xFF7FFFFF, 0x4F000000, 0xCF000000, 0x4F800000, 0x5F000000, 0xDF000000, 0x5F800000, 0x3F000000, 0xBF000000, 0x40200000, 0x3FC00000, 0x4EFFFFFF, 0x33000000};
    static const u64 d[] = {0, 1ull << 63, 0x3FF0000000000000, 0xBFF0000000000000, 0x7FF0000000000000, 0xFFF0000000000000, 0x7FF8000000000000, 0xFFF8000000000001, 0x7FF0000000000001, 0xFFF4000000000000, 1,
                            0x000FFFFFFFFFFFFF, 0x0010000000000000, 0x7FEFFFFFFFFFFFFF, 0x41E0000000000000, 0xC1E0000000000000, 0x41DFFFFFFFE00000, 0x41F0000000000000, 0x43E0000000000000, 0xC3E0000000000000,
                            0x43F0000000000000, 0x3FE0000000000000, 0x3FF8000000000000, 0x47EFFFFFE0000000, 0x36A0000000000000, 0x3810000000000000, 0x41EFFFFFFFE00000, 0xC1E0000000100000};
    switch (r() % 8) {
    case 0: case 1: return s[r() % std::size(s)] | u64{s[r() % std::size(s)]} << 32;
    case 2: return d[r() % std::size(d)];
    case 3: { const float a = static_cast<float>(static_cast<i32>(r()) >> (r() % 31)) / 16, b = static_cast<float>(static_cast<i32>(r()) >> (r() % 31)) / 16; u64 v; std::memcpy(&v, &a, 4); std::memcpy(reinterpret_cast<u8*>(&v) + 4, &b, 4); return v; }
    case 4: { const double a = static_cast<double>(static_cast<i64>(r()) >> (r() % 63)) / 16; u64 v; std::memcpy(&v, &a, 8); return v; }
    case 5: { u64 v = 0; static const u8 e[] = {0, 1, 0x7F, 0x80, 0x81, 0xFF, 0xFE, 16, 32, 0xE0}; for (int k = 0; k < 8; ++k) v = v << 8 | e[r() % std::size(e)]; return v; }
    default: return r();
    }
}

u64 RandomReg(std::mt19937_64& r) {
    switch (r() % 8) {
    case 0: case 1: case 2: return kData + (r() % 0x7F00);                 // a data pointer
    case 3: return r() % 64;
    case 4: { static const u64 e[] = {0, ~0ull, 0x8000000000000000ull, 0x7FFFFFFFFFFFFFFFull, 0x80000000ull, 0x7FFFFFFFull, 0xFFFFFFFFull, 1}; return e[r() % 8]; }
    case 5: return kBase + 4 * (r() % kProgLen);                          // a code address (for RET/BR)
    default: return r();
    }
}

// jit/simd.h: x86 finds underflow after rounding, ARM before. The flag may be missing when a result became the
// smallest normal number, and nothing else may differ.
bool g_x86_underflow = false;
int g_underflow_differs = 0;
std::string Diff(const State& a, const State& b) {
    char t[160];
    for (int i = 0; i < 31; ++i) if (a.x[i] != b.x[i]) { std::snprintf(t, sizeof t, "x%d %016llx vs %016llx", i, (unsigned long long)a.x[i], (unsigned long long)b.x[i]); return t; }
    if (a.sp != b.sp) return "sp";
    if (a.pc != b.pc) { std::snprintf(t, sizeof t, "pc %llx vs %llx", (unsigned long long)a.pc, (unsigned long long)b.pc); return t; }
    if (a.n != b.n || a.z != b.z || a.c != b.c || a.v != b.v) { std::snprintf(t, sizeof t, "nzcv %d%d%d%d vs %d%d%d%d", a.n, a.z, a.c, a.v, b.n, b.z, b.c, b.v); return t; }
    if (std::memcmp(a.vreg, b.vreg, sizeof a.vreg)) { for (int i = 0; i < 32; ++i) if (std::memcmp(a.vreg[i], b.vreg[i], 16)) { std::snprintf(t, sizeof t, "v%d %016llx:%016llx vs %016llx:%016llx", i, (unsigned long long)a.vreg[i][1], (unsigned long long)a.vreg[i][0], (unsigned long long)b.vreg[i][1], (unsigned long long)b.vreg[i][0]); return t; } }
    if (a.aarch32 != b.aarch32 || a.thumb != b.thumb || a.itstate != b.itstate || a.q != b.q || a.ge != b.ge) return "aarch32 PSTATE (T/IT/Q/GE)";
    if (g_x86_underflow && a.fpcr == b.fpcr && a.fpcr >> 24 & 1 && !((a.fpsr ^ b.fpsr) & ~0x98u)) {} // (flush to zero: the flags of subnormal numbers)
    else if (g_x86_underflow && a.fpcr == b.fpcr && a.fpsr == (b.fpsr | 8) && a.fpsr != b.fpsr) ++g_underflow_differs;
    else if (a.fpcr != b.fpcr || a.fpsr != b.fpsr) { std::snprintf(t, sizeof t, "fpcr/fpsr %x %x vs %x %x", a.fpcr, a.fpsr, b.fpcr, b.fpsr); return t; }
    if (a.excl_valid != b.excl_valid || (a.excl_valid && (a.excl_addr != b.excl_addr || a.excl_size != b.excl_size))) return "exclusive monitor";
    if (a.tpidr_el0 != b.tpidr_el0) return "tpidr";
    return "";
}
// ---- AArch32 programs
bool g_fp32 = false; // --a32-fp, --t32-fp: floating-point and Advanced SIMD instructions
u32 RandomA32Fp(std::mt19937_64& r, bool thumb) { // the A32 encoding
    for (;;) {
        u32 w = static_cast<u32>(r());
        const u32 cond = thumb || r() % 3 ? 14u : static_cast<u32>(r() % 15);
        switch (r() % 10) {
        case 0: case 1: case 2: w = cond << 28 | 0x0E000A00u | (w & 0x00FFF1FFu); break;                                       // arithmetic, transfers
        case 3: w = cond << 28 | 0x0C000A00u | (w & 0x01F0F13Fu) | 13u << 16 | (r() % 4 ? 0 : w & 0x000F0000u); break;       // loads and stores
        case 4: w = 0xFE000A00u | (w & 0x00FFF1FFu); break;
        case 5: w = 0xF4000000u | (w & 0x00EFFFFFu); if (r() % 8) w = (w & ~0x000F0000u) | 13u << 16; if (r() % 2) w &= ~0x30u; if (r() % 2) w |= 15; break;
        default: w = 0xF2000000u | (w & 0x01FFFFFFu); break;
        }
        if (A32Interpreter::ClassifyArm(w).reason != Halt::None && r() % 50) continue;
        return w;
    }
}
u32 ToT32(u32 w) {
    if ((w >> 25) == 0x79) return 0xEF000000u | (w >> 24 & 1) << 28 | (w & 0x00FFFFFFu);
    if ((w >> 24) == 0xF4) return 0xF9000000u | (w & 0x00FFFFFFu);
    return w;
}
u32 RandomA32(std::mt19937_64& r, unsigned pos) {
    const unsigned k = r() % 100;
    const i32 off = (r() % 4 == 0 && pos > 4) ? -static_cast<i32>(2 + r() % 5) : static_cast<i32>(r() % 6) - 1; // words from PC+8
    const u32 cond = r() % 3 ? 14u : static_cast<u32>(r() % 15);
    if (g_fp32 && r() % 10 < 8) return RandomA32Fp(r, false);
    if (k < 6) return (cond << 28) | 0x0A000000u | (static_cast<u32>(r() & 1) << 24) | (static_cast<u32>(off) & 0xFFFFFF); // B/BL
    if (k < 7) return (cond << 28) | 0x012FFF1Eu; // BX LR
    for (;;) {
        u32 w = static_cast<u32>(r());
        w = (w & 0x0FFFFFFFu) | ((r() % 4 ? cond : static_cast<u32>(r() % 16)) << 28);
        const unsigned cls = r() % 10;
        if (cls < 5) w &= ~(3u << 26);                              // data processing / multiply / extra load-store
        else if (cls < 8) { w = (w & ~(3u << 26)) | (1u << 26); if (r() % 4) w = (w & ~(15u << 16)) | (13u << 16); } // load/store, mostly SP-based
        if ((w & 0x0F000000u) == 0x0F000000u && r() % 4) continue; // fewer SVCs: they end the program
        const cpu::HaltInfo h = A32Interpreter::ClassifyArm(w);
        if (h.reason != Halt::None && r() % 20) continue;
        return w;
    }
}

// one T32 instruction: 1 or 2 halfwords appended to `out`
void RandomT32(std::mt19937_64& r, unsigned pos, std::vector<u16>& out) {
    const unsigned k = r() % 100;
    const i32 off = (r() % 4 == 0 && pos > 6) ? -static_cast<i32>(3 + r() % 6) : static_cast<i32>(r() % 8) - 1; // halfwords from PC+4
    if (g_fp32 && k >= 12 && r() % 10 < 8) {
        const u32 w = ToT32(RandomA32Fp(r, true));
        out.push_back(static_cast<u16>(w >> 16));
        out.push_back(static_cast<u16>(w));
        return;
    }
    if (k < 4) { out.push_back(static_cast<u16>(0xD000 | ((r() % 14) << 8) | (static_cast<u32>(off) & 0xFF))); return; } // B<c>
    if (k < 6) { out.push_back(static_cast<u16>(0xE000 | (static_cast<u32>(off) & 0x7FF))); return; }                    // B
    if (k < 8) { const u32 o = static_cast<u32>(r() % 12); out.push_back(static_cast<u16>(0xB100 | ((r() & 1) << 11) | ((o & 0x1F) << 3) | (r() % 8))); return; } // CBZ/CBNZ (forward)
    if (k < 9) { // BL / B.W, short forward
        const u32 imm = static_cast<u32>(r() % 8) & 0x7FF;
        out.push_back(0xF000);
        out.push_back(static_cast<u16>((r() & 1 ? 0xF800 : 0xB800) | imm));
        return;
    }
    if (k < 10) { out.push_back(0x4770); return; } // BX LR
    if (k < 12) { out.push_back(static_cast<u16>(0xBF00 | (r() % 14) << 4 | (1u + r() % 15))); return; } // IT
    for (;;) {
        if (r() % 10 < 7) {
            const u16 h = static_cast<u16>(r());
            if ((h >> 11) >= 0x1D) continue;
            if (A32Interpreter::ClassifyThumb(h).reason != Halt::None && r() % 20) continue;
            out.push_back(h);
            return;
        }
        u16 h1 = static_cast<u16>(0xE800 + r() % 0x1800);
        if ((h1 >> 11) < 0x1D) continue;
        u16 h2 = static_cast<u16>(r());
        if ((h1 & 0xFE00) == 0xF800 && r() % 4) h1 = static_cast<u16>((h1 & 0xFFF0) | 13); // loads/stores: mostly SP-based
        const u32 w = (u32{h1} << 16) | h2;
        if (A32Interpreter::ClassifyThumb(w).reason != Halt::None && r() % 20) continue;
        out.push_back(h1);
        out.push_back(h2);
        return;
    }
}

u64 RandomReg32(std::mt19937_64& r, bool thumb) {
    switch (r() % 11) {
    case 0: case 1: case 2: case 8: case 9: case 10: return kData + (r() % 0x7F00);
    case 3: return r() % 64;
    case 4: { static const u32 e[] = {0, ~0u, 0x80000000u, 0x7FFFFFFFu, 0xFFFFu, 0x8000u, 0xFFu, 1}; return e[r() % 8]; }
    case 5: return (kBase + 2 * (r() % kProgLen)) | (thumb ? 1 : 0) | (r() % 8 == 0 ? 1 : 0); // code address (BX LR), now and then switching state
    default: return static_cast<u32>(r());
    }
}

bool g_a64_host = false; // --a64-host
void Host(jit::JitOptions& o) { if (g_a64_host) UseA64HostSim(o); }

int Check32(bool thumb, int programs, u64 seed, bool verbose, int only) {
    std::mt19937_64 rng(seed);
    int bad = 0;
    u64 total_insts = 0, native = 0, fallback = 0;
    for (int p = 0; p < programs && bad < 10; ++p) {
        std::vector<u8> code;
        if (thumb) {
            std::vector<u16> hw;
            for (unsigned k = 0; hw.size() < 2 * kProgLen - 2; ++k) RandomT32(rng, k, hw);
            hw.push_back(0xBE00); // BKPT
            code.resize(hw.size() * 2);
            std::memcpy(code.data(), hw.data(), code.size());
        } else {
            std::vector<u32> ws;
            for (unsigned k = 0; k < kProgLen; ++k) ws.push_back(RandomA32(rng, k));
            ws.push_back(0xE1200070u); // BKPT
            code.resize(ws.size() * 4);
            std::memcpy(code.data(), ws.data(), code.size());
        }
        State init;
        init.aarch32 = true;
        init.thumb = thumb;
        for (int i = 0; i < 15; ++i) init.x[i] = RandomReg32(rng, thumb);
        init.x[13] = kData + 0x3000 + (rng() % 0x100) * 8;
        init.pc = kBase;
        init.n = rng() & 1; init.z = rng() & 1; init.c = rng() & 1; init.v = rng() & 1;
        init.q = rng() & 1; init.ge = static_cast<u8>(rng() % 16);
        for (auto& v : init.vreg) { v[0] = g_fp32 ? RandomLanes(rng) : rng(); v[1] = g_fp32 ? RandomLanes(rng) : rng(); }
        if (g_fp32 && rng() % 4 == 0) init.fpcr = static_cast<u32>(rng()) & 0x03C00000u;
        std::vector<u8> data(kSize - (kData - kBase));
        for (auto& b : data) b = static_cast<u8>(rng());
        if (g_fp32) for (size_t k = 0; k < data.size(); k += 8) { const u64 v = RandomLanes(rng); std::memcpy(&data[k], &v, 8); }
        const u64 budget = 64 + rng() % 400;
        if (only >= 0 && p != only) continue;
        auto setup = [&](FlatMemory& m) {
            m.Write(kBase, code.data(), code.size());
            m.Write(kData, data.data(), data.size());
        };
        FlatMemory mi(kBase, kSize);
        setup(mi);
        A32Interpreter ref(mi);
        ref.state() = init;
        const HaltInfo hr = ref.Run(budget);
        if (std::getenv("NEXUS_JIT_CHECK_HALTS")) std::printf("halt %d %s\n", int(hr.reason), hr.what ? hr.what : "");
        for (int mode = 0; mode < 3; ++mode) {
            g_running = {p, mode};
            FlatMemory mj(kBase, kSize);
            setup(mj);
            jit::JitOptions o;
            o.optimize = mode == 0;
            o.translate.interp_only = mode == 2;
            Host(o);
            jit::Jit j(mj, o);
            j.state() = init;
            const HaltInfo hj = j.Run(budget);
            std::string why;
            if (hr.reason != hj.reason) why = "halt reason " + std::to_string(int(hr.reason)) + " vs " + std::to_string(int(hj.reason));
            else if (hr.reason == Halt::MemoryFault && (hr.addr != hj.addr || hr.fault != hj.fault || hr.access != hj.access || hr.word != hj.word)) why = "fault details";
            else if ((hr.reason == Halt::Svc || hr.reason == Halt::Brk) && hr.imm != hj.imm) why = "imm";
            else if (std::strcmp(hr.what ? hr.what : "", hj.what ? hj.what : "") && hr.reason != Halt::StepLimit) why = std::string("what: ") + hr.what + " vs " + hj.what;
            else if (ref.instructions() != j.instructions()) why = "instruction count " + std::to_string(ref.instructions()) + " vs " + std::to_string(j.instructions());
            else why = Diff(ref.state(), j.state());
            if (why.empty()) {
                std::vector<u8> a(kSize), b(kSize);
                mi.Read(kBase, a.data(), kSize, Access::Read);
                mj.Read(kBase, b.data(), kSize, Access::Read);
                if (a != b) why = "memory";
            }
            if (mode == 0) { total_insts += ref.instructions(); native += j.stats().guest_insts_compiled; fallback += j.stats().interp_fallback_insts; }
            if (!why.empty()) {
                ++bad;
                std::printf("MISMATCH %s program %d (seed %llu) mode %s: %s (budget %llu, ref halt %d at pc %llx)\n", thumb ? "T32" : "A32", p, (unsigned long long)seed,
                            mode == 0 ? "optimized" : mode == 1 ? "unoptimized" : "interp-only", why.c_str(), (unsigned long long)budget, int(hr.reason), (unsigned long long)ref.state().pc);
                if (verbose) {
                    FlatMemory mt(kBase, kSize);
                    setup(mt);
                    A32Interpreter tr(mt);
                    tr.state() = init;
                    std::vector<std::string> lines;
                    for (u64 n = 0; n < budget; ++n) {
                        const u64 pc = tr.state().pc;
                        const bool t = tr.state().thumb;
                        u32 w = 0;
                        mt.Read(pc, &w, 4, Access::Read);
                        const HaltInfo h = tr.Step();
                        char line[200];
                        std::snprintf(line, sizeof line, "  ref step %llu: %s pc %llx word %08x -> halt %d %s | r0..3 %llx %llx %llx %llx nzcv %d%d%d%d", (unsigned long long)n, t ? "T" : "A",
                                      (unsigned long long)pc, t ? ((w & 0xFFFF) << 16 | (w >> 16)) : w, int(h.reason), h.what ? h.what : "",
                                      (unsigned long long)tr.state().x[0], (unsigned long long)tr.state().x[1], (unsigned long long)tr.state().x[2], (unsigned long long)tr.state().x[3],
                                      tr.state().n, tr.state().z, tr.state().c, tr.state().v);
                        lines.push_back(line);
                        if (h.reason != Halt::None) break;
                    }
                    for (size_t k = lines.size() > 40 ? lines.size() - 40 : 0; k < lines.size(); ++k) std::printf("%s\n", lines[k].c_str());
                    std::printf("  jit halt %d %s addr %llx pc %llx count %llu\n", int(hj.reason), hj.what ? hj.what : "", (unsigned long long)hj.addr, (unsigned long long)j.state().pc, (unsigned long long)j.instructions());
                }
                break;
            }
        }
    }
    std::printf("jit_check %s: %d programs, %llu guest instructions executed (reference), mismatches %d; "
                "translated-instruction slots %llu, interpreter fallbacks executed %llu\n",
                thumb ? "T32" : "A32", programs, (unsigned long long)total_insts, bad, (unsigned long long)native, (unsigned long long)fallback);
    return bad ? 1 : 0;
}
} // namespace

int main(int argc, char** argv) {
    WatchForCrashes();
    if (argc > 1 && !std::strcmp(argv[1], "--a64-host")) { g_a64_host = true; --argc; ++argv; }
    if (!g_a64_host && !jit::Jit::HostSupported()) { std::printf("SKIP: no recompiler back end for this host\n"); return 77; }
    if (argc > 1 && (!std::strncmp(argv[1], "--a32", 5) || !std::strncmp(argv[1], "--t32", 5))) {
        g_fp32 = !std::strcmp(argv[1] + 5, "-fp");
        g_x86_underflow = g_fp32 && !g_a64_host && jit::kHostIsa == jit::HostIsa::X64;
        const bool thumb = argv[1][2] == 't';
        return Check32(thumb, argc > 2 ? std::atoi(argv[2]) : 2000, argc > 3 ? std::strtoull(argv[3], nullptr, 0) : 1,
                       argc > 4 && !std::strcmp(argv[4], "-v"), argc > 5 ? std::atoi(argv[5]) : -1);
    }
    if (argc > 1 && !std::strcmp(argv[1], "--simd")) { g_simd = true; g_x86_underflow = !g_a64_host && jit::kHostIsa == jit::HostIsa::X64; --argc; ++argv; }
    const int programs = argc > 1 ? std::atoi(argv[1]) : 2000;
    const u64 seed = argc > 2 ? std::strtoull(argv[2], nullptr, 0) : 1;
    const bool verbose = argc > 3 && !std::strcmp(argv[3], "-v");
    const int only = argc > 4 ? std::atoi(argv[4]) : -1; // run just this program (the random stream is unchanged)
    std::mt19937_64 rng(seed);
    int bad = 0;
    u64 total_insts = 0, native = 0, fallback = 0;
    for (int p = 0; p < programs && bad < 10; ++p) {
        u32 prog[kProgLen + 1];
        for (unsigned k = 0; k < kProgLen; ++k) prog[k] = g_simd ? RandomSimd(rng) : RandomInst(rng, k);
        prog[kProgLen] = 0xD4200000u; // BRK #0
        State init;
        for (int i = 0; i < 31; ++i) init.x[i] = RandomReg(rng);
        init.sp = kData + 0x3000 + (rng() % 0x100) * 16; // middle of the data window
        init.pc = kBase;
        init.n = rng() & 1; init.z = rng() & 1; init.c = rng() & 1; init.v = rng() & 1;
        if (g_simd && rng() % 2) { static constexpr u32 kModes[6] = {1u << 24, 3u << 24, 2u << 24, 3u << 24 | 1u << 19, 1u << 24 | 1u << 22, 1u << 19}; init.fpcr = kModes[rng() % 6]; }
        for (auto& v : init.vreg) { v[0] = g_simd ? RandomLanes(rng) : rng(); v[1] = g_simd ? RandomLanes(rng) : rng(); }
        std::vector<u8> data(kSize - (kData - kBase));
        for (auto& b : data) b = static_cast<u8>(rng());
        const u64 budget = 64 + rng() % 400;
        if (only >= 0 && p != only) continue;

        auto setup = [&](FlatMemory& m) {
            m.Write(kBase, prog, sizeof prog);
            m.Write(kData, data.data(), data.size());
        };
        FlatMemory mi(kBase, kSize);
        setup(mi);
        Interpreter ref(mi);
        ref.state() = init;
        const HaltInfo hr = ref.Run(budget);

        for (int mode = 0; mode < 3; ++mode) {
            g_running = {p, mode};
            FlatMemory mj(kBase, kSize);
            setup(mj);
            jit::JitOptions o;
            o.optimize = mode == 0;
            o.translate.interp_only = mode == 2;
            Host(o);
            jit::Jit j(mj, o);
            j.state() = init;
            const HaltInfo hj = j.Run(budget);
            std::string why;
            if (hr.reason != hj.reason) why = "halt reason " + std::to_string(int(hr.reason)) + " vs " + std::to_string(int(hj.reason));
            else if (hr.reason == Halt::MemoryFault && (hr.addr != hj.addr || hr.fault != hj.fault || hr.access != hj.access || hr.word != hj.word)) why = "fault details";
            else if ((hr.reason == Halt::Svc || hr.reason == Halt::Brk) && hr.imm != hj.imm) why = "imm";
            else if (std::strcmp(hr.what ? hr.what : "", hj.what ? hj.what : "") && hr.reason != Halt::StepLimit) why = std::string("what: ") + hr.what + " vs " + hj.what;
            else if (ref.instructions() != j.instructions()) why = "instruction count " + std::to_string(ref.instructions()) + " vs " + std::to_string(j.instructions());
            else why = Diff(ref.state(), j.state());
            if (why.empty()) {
                std::vector<u8> a(kSize), b(kSize);
                mi.Read(kBase, a.data(), kSize, Access::Read);
                mj.Read(kBase, b.data(), kSize, Access::Read);
                if (a != b) why = "memory";
            }
            if (mode == 0) { total_insts += ref.instructions(); native += j.stats().guest_insts_compiled; fallback += j.stats().interp_fallback_insts; }
            if (!why.empty()) {
                ++bad;
                std::printf("MISMATCH program %d (seed %llu) mode %s: %s (budget %llu, ref halt %d at pc %llx)\n", p, (unsigned long long)seed,
                            mode == 0 ? "optimized" : mode == 1 ? "unoptimized" : "interp-only", why.c_str(), (unsigned long long)budget, int(hr.reason), (unsigned long long)ref.state().pc);
                if (g_simd) { // which instruction: each one alone, from the state the interpreter has before it
                    FlatMemory mt(kBase, kSize);
                    setup(mt);
                    Interpreter tr(mt);
                    tr.state() = init;
                    for (unsigned k = 0; k < kProgLen; ++k) {
                        const State before = tr.state();
                        jit::JitOptions one = o;
                        one.translate.max_insts = 1;
                        jit::Jit j1(mt, one);
                        j1.state() = before;
                        if (tr.Step().reason != Halt::None) break;
                        j1.Run(1);
                        const Inst i = Decode(prog[k]);
                        if (const std::string d1 = Diff(tr.state(), j1.state()); !d1.empty())
                            std::printf("  %08x %s: %s; n %016llx:%016llx m %016llx:%016llx d %016llx:%016llx fpsr %x\n", prog[k], i.name, d1.c_str(), (unsigned long long)before.vreg[i.rn][1], (unsigned long long)before.vreg[i.rn][0],
                                        (unsigned long long)before.vreg[i.rm][1], (unsigned long long)before.vreg[i.rm][0], (unsigned long long)before.vreg[i.rd][1], (unsigned long long)before.vreg[i.rd][0], before.fpsr);
                    }
                }
                if (verbose) {
                    for (unsigned k = 0; k < kProgLen; ++k) std::printf("  %04llx: %08x %s\n", (unsigned long long)(kBase + 4 * k), prog[k], Decode(prog[k]).name);
                    // reference trace (last 40 steps) and both halts
                    FlatMemory mt(kBase, kSize);
                    setup(mt);
                    Interpreter tr(mt);
                    tr.state() = init;
                    std::vector<std::string> lines;
                    for (u64 n = 0; n < budget; ++n) {
                        const u64 pc = tr.state().pc;
                        const HaltInfo h = tr.Step();
                        char t[128];
                        std::snprintf(t, sizeof t, "  ref step %llu: pc %llx -> halt %d %s", (unsigned long long)n, (unsigned long long)pc, int(h.reason), h.what ? h.what : "");
                        lines.push_back(t);
                        if (h.reason != Halt::None) break;
                    }
                    for (size_t k = lines.size() > 40 ? lines.size() - 40 : 0; k < lines.size(); ++k) std::printf("%s\n", lines[k].c_str());
                    std::printf("  jit halt %d %s addr %llx pc %llx\n", int(hj.reason), hj.what ? hj.what : "", (unsigned long long)hj.addr, (unsigned long long)j.state().pc);
                }
                break;
            }
        }
    }
    std::printf("jit_check: %d programs, %llu guest instructions executed (reference), mismatches %d; "
                "translated-instruction slots %llu, interpreter fallbacks executed %llu\n",
                programs, (unsigned long long)total_insts, bad, (unsigned long long)native, (unsigned long long)fallback);
    if (g_x86_underflow) std::printf("runs that differ in the underflow flag alone (jit/simd.h): %d\n", g_underflow_differs);
    return bad ? 1 : 0;
}
