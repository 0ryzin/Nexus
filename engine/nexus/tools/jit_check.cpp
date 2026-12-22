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
//   jit_check [--a64-host] [--a32|--t32] [programs] [seed] [-v [only-this-program]]
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
    case Op::Barrier: case Op::Mrs: case Op::Msr: case Op::FpData2: case Op::FpCompare: case Op::Simd: case Op::Undefined:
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
    for (;;) {
        const u32 w = static_cast<u32>(r());
        const Inst i = Decode(w);
        if (!Wanted(i.op)) continue;
        if (i.op == Op::Undefined && r() % 20) continue; // a few undefined encodings, to test that halt path
        if ((i.op == Op::FpData2 || i.op == Op::FpCompare || i.op == Op::Simd || i.op == Op::Mrs || i.op == Op::Msr) && r() % 3) continue;
        // most loads/stores use SP (kept inside the data window) as the base, so programs run deep
        // instead of faulting on their first random address; the rest keep their random base
        const bool ldst = i.op == Op::LoadStoreImm || i.op == Op::LoadStoreReg || i.op == Op::LoadStorePair || i.op == Op::LoadStoreExcl;
        if (ldst && r() % 4) {
            const u32 w2 = (w & ~(31u << 5)) | (31u << 5);
            if (Decode(w2).op == i.op) return w2;
        }
        return w;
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

std::string Diff(const State& a, const State& b) {
    char t[160];
    for (int i = 0; i < 31; ++i) if (a.x[i] != b.x[i]) { std::snprintf(t, sizeof t, "x%d %016llx vs %016llx", i, (unsigned long long)a.x[i], (unsigned long long)b.x[i]); return t; }
    if (a.sp != b.sp) return "sp";
    if (a.pc != b.pc) { std::snprintf(t, sizeof t, "pc %llx vs %llx", (unsigned long long)a.pc, (unsigned long long)b.pc); return t; }
    if (a.n != b.n || a.z != b.z || a.c != b.c || a.v != b.v) { std::snprintf(t, sizeof t, "nzcv %d%d%d%d vs %d%d%d%d", a.n, a.z, a.c, a.v, b.n, b.z, b.c, b.v); return t; }
    if (std::memcmp(a.vreg, b.vreg, sizeof a.vreg)) return "vreg";
    if (a.aarch32 != b.aarch32 || a.thumb != b.thumb || a.itstate != b.itstate || a.q != b.q || a.ge != b.ge) return "aarch32 PSTATE (T/IT/Q/GE)";
    if (a.fpcr != b.fpcr || a.fpsr != b.fpsr) return "fpcr/fpsr";
    if (a.excl_valid != b.excl_valid || (a.excl_valid && (a.excl_addr != b.excl_addr || a.excl_size != b.excl_size))) return "exclusive monitor";
    if (a.tpidr_el0 != b.tpidr_el0) return "tpidr";
    return "";
}
// ---- AArch32 programs
u32 RandomA32(std::mt19937_64& r, unsigned pos) {
    const unsigned k = r() % 100;
    const i32 off = (r() % 4 == 0 && pos > 4) ? -static_cast<i32>(2 + r() % 5) : static_cast<i32>(r() % 6) - 1; // words from PC+8
    const u32 cond = r() % 3 ? 14u : static_cast<u32>(r() % 15);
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
        for (auto& v : init.vreg) { v[0] = rng(); v[1] = rng(); }
        std::vector<u8> data(kSize - (kData - kBase));
        for (auto& b : data) b = static_cast<u8>(rng());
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
    if (argc > 1 && !std::strcmp(argv[1], "--a64-host")) { g_a64_host = true; --argc; ++argv; }
    if (!g_a64_host && !jit::Jit::HostSupported()) { std::printf("SKIP: no recompiler back end for this host\n"); return 77; }
    if (argc > 1 && (!std::strcmp(argv[1], "--a32") || !std::strcmp(argv[1], "--t32"))) {
        const bool thumb = !std::strcmp(argv[1], "--t32");
        return Check32(thumb, argc > 2 ? std::atoi(argv[2]) : 2000, argc > 3 ? std::strtoull(argv[3], nullptr, 0) : 1,
                       argc > 4 && !std::strcmp(argv[4], "-v"), argc > 5 ? std::atoi(argv[5]) : -1);
    }
    const int programs = argc > 1 ? std::atoi(argv[1]) : 2000;
    const u64 seed = argc > 2 ? std::strtoull(argv[2], nullptr, 0) : 1;
    const bool verbose = argc > 3 && !std::strcmp(argv[3], "-v");
    const int only = argc > 4 ? std::atoi(argv[4]) : -1; // run just this program (the random stream is unchanged)
    std::mt19937_64 rng(seed);
    int bad = 0;
    u64 total_insts = 0, native = 0, fallback = 0;
    for (int p = 0; p < programs && bad < 10; ++p) {
        u32 prog[kProgLen + 1];
        for (unsigned k = 0; k < kProgLen; ++k) prog[k] = RandomInst(rng, k);
        prog[kProgLen] = 0xD4200000u; // BRK #0
        State init;
        for (int i = 0; i < 31; ++i) init.x[i] = RandomReg(rng);
        init.sp = kData + 0x3000 + (rng() % 0x100) * 16; // middle of the data window
        init.pc = kBase;
        init.n = rng() & 1; init.z = rng() & 1; init.c = rng() & 1; init.v = rng() & 1;
        for (auto& v : init.vreg) { v[0] = rng(); v[1] = rng(); }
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
    return bad ? 1 : 0;
}
