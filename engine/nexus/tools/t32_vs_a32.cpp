// SPDX-License-Identifier: GPL-3.0-or-later
// Runs pairs of equivalent instructions, a T32 encoding and the A32 encoding of the same assembly
// text (pairs made by t32_equiv_check.py with LLVM), on identical random states and reports any
// difference in registers (core, FP/SIMD, FPSCR), flags, Q/GE, the exclusive monitor, memory or
// the halt. The A32
// interpreter is verified against an independent oracle (a32_oracle.py), so this checks the T32
// decoder and its execution, including the T32 -> A32 re-encodings, through a mapping NEXUS did
// not write. Input lines: "<t32 hex> <a32 hex> <text>"; output: one line per mismatching pair.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "cpu/a32_interp.h"

using namespace nexus;
using namespace nexus::cpu;

namespace {
// code sits above the data window, so small base registers plus an offset cannot reach it (the T32
// and A32 code bytes differ, and reading them would make a false mismatch)
constexpr u64 kData = 0x10000, kDataSize = 0x4000, kCode = kData + kDataSize; // bases <= +0x1800, +imm12 < +0x2804

struct Machine {
    FlatMemory mem{kData, kDataSize + 0x10};
    A32Interpreter cpu{mem};
};

u32 RandReg(std::mt19937_64& r) {
    switch (r() % 5) {
    case 0: case 1: return static_cast<u32>(kData + 0x800 + (r() % 0x1000));
    case 2: return static_cast<u32>(r() % 64);
    case 3: return static_cast<u32>(-static_cast<i32>(r() % 64));
    default: return static_cast<u32>(r());
    }
}
} // namespace

int main(int argc, char** argv) {
    const int states = argc > 1 ? std::atoi(argv[1]) : 40;
    char line[512];
    int pairs = 0, bad = 0;
    std::vector<u8> init(kDataSize);
    while (std::fgets(line, sizeof line, stdin)) {
        char text[400] = {};
        unsigned long t32 = 0, a32 = 0;
        if (std::sscanf(line, "%lx %lx %399[^\n]", &t32, &a32, text) < 2) continue;
        ++pairs;
        std::mt19937_64 rng(t32 * 0x9E3779B97F4A7C15ull ^ a32);
        for (int k = 0; k < states; ++k) {
            Machine T, A;
            State st;
            st.aarch32 = true;
            for (int r = 0; r < 15; ++r) st.x[r] = RandReg(rng);
            st.n = rng() & 1; st.z = rng() & 1; st.c = rng() & 1; st.v = rng() & 1; st.q = rng() & 1;
            st.ge = static_cast<u8>(rng() & 15);
            st.excl_valid = rng() & 1;
            st.excl_addr = st.x[rng() % 15];
            st.excl_size = static_cast<u8>(1u << (rng() % 4));
            st.tpidr_el0 = rng(); st.tpidrro_el0 = rng();
            for (auto& v : st.vreg) { v[0] = rng(); v[1] = rng(); }
            st.fpcr = static_cast<u32>(rng()) & 0x07C00000;
            st.fpsr = static_cast<u32>(rng()) & 0xF800009F;
            for (size_t b = 0; b < init.size(); b += 8) { const u64 v = rng(); std::memcpy(&init[b], &v, 8); }
            T.mem.Write(kData, init.data(), init.size());
            A.mem.Write(kData, init.data(), init.size());
            State& ts = T.cpu.state(); ts = st; ts.thumb = true; ts.pc = kCode;
            State& as = A.cpu.state(); as = st; as.thumb = false; as.pc = kCode;
            const bool wide = t32 > 0xFFFF;
            if (wide) { T.mem.WriteValue<u16>(kCode, static_cast<u16>(t32 >> 16)); T.mem.WriteValue<u16>(kCode + 2, static_cast<u16>(t32)); }
            else T.mem.WriteValue<u16>(kCode, static_cast<u16>(t32));
            A.mem.WriteValue<u32>(kCode, static_cast<u32>(a32));
            const HaltInfo th = T.cpu.Step(), ah = A.cpu.Step();
            std::string why;
            if (th.reason != ah.reason) why = "halt reason " + std::to_string(int(th.reason)) + " vs " + std::to_string(int(ah.reason)) + " (" + th.what + " / " + ah.what + ")";
            else if (th.reason == Halt::MemoryFault && (th.addr != ah.addr || th.fault != ah.fault || th.access != ah.access)) why = "fault";
            else if (th.reason == Halt::None || th.reason == Halt::Svc) {
                for (int r = 0; r < 15 && why.empty(); ++r)
                    if (static_cast<u32>(ts.x[r]) != static_cast<u32>(as.x[r])) {
                        char b[96]; std::snprintf(b, sizeof b, "r%d %08x vs %08x", r, (u32)ts.x[r], (u32)as.x[r]); why = b;
                    }
                if (why.empty() && (ts.n != as.n || ts.z != as.z || ts.c != as.c || ts.v != as.v)) why = "nzcv";
                if (why.empty() && (ts.q != as.q || ts.ge != as.ge)) why = "q/ge";
                if (why.empty() && (ts.excl_valid != as.excl_valid || (ts.excl_valid && (ts.excl_addr != as.excl_addr || ts.excl_size != as.excl_size)))) why = "exclusive monitor";
                if (why.empty() && ts.tpidr_el0 != as.tpidr_el0) why = "tpidr";
                for (int v = 0; v < 32 && why.empty(); ++v)
                    if (ts.vreg[v][0] != as.vreg[v][0] || ts.vreg[v][1] != as.vreg[v][1]) why = "V" + std::to_string(v);
                if (why.empty() && (ts.fpcr != as.fpcr || ts.fpsr != as.fpsr)) why = "fpscr";
                if (why.empty() && (ts.pc != kCode + (wide ? 4 : 2) || as.pc != kCode + 4 || !ts.thumb || as.thumb)) why = "pc/state";
                if (why.empty()) {
                    static std::vector<u8> tb(kDataSize), ab(kDataSize);
                    T.mem.Read(kData, tb.data(), kDataSize, Access::Read);
                    A.mem.Read(kData, ab.data(), kDataSize, Access::Read);
                    if (tb != ab) why = "memory";
                }
            }
            if (!why.empty()) {
                ++bad;
                std::printf("MISMATCH %lx %08lx %s: %s\n", t32, a32, text, why.c_str());
                break;
            }
        }
    }
    std::printf("pairs %d, mismatching %d\n", pairs, bad);
    return bad ? 1 : 0;
}
