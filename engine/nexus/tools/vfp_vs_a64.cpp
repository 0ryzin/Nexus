// SPDX-License-Identifier: GPL-3.0-or-later
// Runs an AArch32 VFP instruction and an equivalent A64 sequence (pairs made by vfp_equiv_check.py,
// both assembled by LLVM) on identical random states and compares the result. The A64 interpreter's
// floating point is verified against Arm hardware (hw_check_a64), and both use the same soft-float
// core, so this checks the VFP decoder, operand routing and operation order (non-fused VMLA family,
// negations, conversions, FPSCR flags) against hardware-checked behaviour.
// Register mapping: A32 S4k and D2k are the low 32 / 64 bits of V k, which A64 addresses directly.
// Input lines: "a32 ; a64,a64,... ; kind ; a32 dest ; rmode ; text" with kind S (Sd), D (Dd), F
// (FPSCR.NZCV vs PSTATE.NZCV), and for Advanced SIMD Q (A32 Q0 = V0), d (A32 D0 = V0 low half),
// P (Q0 and Q1 = V0 and V1, for two-result instructions); rmode 0-3, '-' (random) or 'S': Advanced
// SIMD, where AArch32 always uses the standard FPSCR value, so the A32 side keeps a random FPSCR and
// the A64 side gets FZ = DN = 1, round to nearest (AHP copied). FPSCR.QC is compared too.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <sstream>
#include <string>
#include <vector>

#include "cpu/a32_interp.h"
#include "cpu/a64_interp.h"

using namespace nexus;
using namespace nexus::cpu;

namespace {
u32 F32(std::mt19937_64& r) {
    static const u32 sp[] = {0, 0x80000000, 0x3F800000, 0xBF800000, 0x7F800000, 0xFF800000, 0x7FC00000, 0xFFC00001,
                             0x7F800001, 0xFF812345, 0x00000001, 0x807FFFFF, 0x00800000, 0x7F7FFFFF, 0x4F000000,
                             0xCF000000, 0x4F800000, 0x3F000000, 0x3FC00000, 0x40200000, 0xC0200000, 0x4EFFFFFF, 0x00012345};
    switch (r() % 4) {
    case 0: return sp[r() % (sizeof sp / sizeof sp[0])];
    case 1: { const float f = static_cast<float>(static_cast<i64>(r() % 2000001) - 1000000) / 8.0f; u32 v; std::memcpy(&v, &f, 4); return v; }
    default: return static_cast<u32>(r());
    }
}
u64 F64(std::mt19937_64& r) {
    static const u64 sp[] = {0, 0x8000000000000000ull, 0x3FF0000000000000ull, 0x7FF0000000000000ull, 0xFFF0000000000000ull,
                             0x7FF8000000000000ull, 0xFFF8000000000001ull, 0x7FF0000000000001ull, 0x0000000000000001ull,
                             0x800FFFFFFFFFFFFFull, 0x41E0000000000000ull, 0xC1E0000000000000ull, 0x41F0000000000000ull,
                             0x3FE0000000000000ull, 0x41DFFFFFFFC00000ull, 0x47EFFFFFE0000000ull, 0x36A0000000000000ull};
    switch (r() % 4) {
    case 0: return sp[r() % (sizeof sp / sizeof sp[0])];
    case 1: { const double d = static_cast<double>(static_cast<i64>(r() % 4000001) - 2000000) / 16.0; u64 v; std::memcpy(&v, &d, 8); return v; }
    case 2: return (u64{F32(r)} << 32) | F32(r);
    default: return r();
    }
}
std::vector<std::string> Split(const std::string& s, char c) {
    std::vector<std::string> out;
    std::stringstream ss(s);
    std::string t;
    while (std::getline(ss, t, c)) out.push_back(t);
    return out;
}
} // namespace

int main(int argc, char** argv) {
    const int states = argc > 1 ? std::atoi(argv[1]) : 200;
    std::string line;
    char buf[1024];
    int pairs = 0, bad = 0;
    while (std::fgets(buf, sizeof buf, stdin)) {
        line = buf;
        if (!line.empty() && line.back() == '\n') line.pop_back();
        const auto f = Split(line, ';');
        if (f.size() < 6) continue;
        const u32 a32 = static_cast<u32>(std::strtoul(f[0].c_str(), nullptr, 16));
        std::vector<u32> a64;
        for (const auto& t : Split(f[1], ',')) a64.push_back(static_cast<u32>(std::strtoul(t.c_str(), nullptr, 16)));
        const char kind = f[2].c_str()[strspn(f[2].c_str(), " ")];
        const unsigned dest = static_cast<unsigned>(std::atoi(f[3].c_str()));
        const std::string rm = f[4];
        ++pairs;
        std::mt19937_64 rng(a32 * 0x9E3779B97F4A7C15ull + a64[0]);
        for (int k = 0; k < states; ++k) {
            State st;
            const bool ints = rm.find('S') != std::string::npos && (rng() & 1);
            for (int v = 0; v < 6; ++v)
                for (int h = 0; h < 2; ++h) {
                    if (!ints) { st.vreg[v][h] = F64(rng); continue; }
                    static const u64 pat[] = {0, ~u64{0}, 0x8000800080008000ull, 0x7FFF7FFF7FFF7FFFull, 0x8080808080808080ull, 0x7F7F7F7F7F7F7F7Full,
                                              0x8000000080000000ull, 0x7FFFFFFF7FFFFFFFull, 0x0101010101010101ull, 0x0000000100000001ull};
                    st.vreg[v][h] = (rng() & 3) == 0 ? pat[rng() % 10] : rng();
                }
            st.n = rng() & 1; st.z = rng() & 1; st.c = rng() & 1; st.v = rng() & 1;
            const bool std_fpscr = rm.find('S') != std::string::npos;
            const u32 mode = (rm.find('-') != std::string::npos || std_fpscr || rm.find('N') != std::string::npos) ? static_cast<u32>(rng() & 3) : static_cast<u32>(std::atoi(rm.c_str()));
            st.fpcr = (static_cast<u32>(rng()) & 0x07000000) | (mode << 22); // AHP DN FZ random, RMode
            st.fpsr = 0;
            for (int r = 0; r < 31; ++r) st.x[r] = rng();
            // A32
            FlatMemory m32(0x1000, 0x100);
            A32Interpreter c32(m32);
            State& s32 = c32.state();
            s32 = st; s32.aarch32 = true; s32.thumb = false; s32.pc = 0x1000;
            m32.WriteValue<u32>(0x1000, a32);
            const HaltInfo h32 = c32.Step();
            // A64
            FlatMemory m64(0x1000, 0x100);
            Interpreter c64(m64);
            State& s64 = c64.state();
            s64 = st; s64.pc = 0x1000;
            if (std_fpscr) s64.fpcr = (st.fpcr & 0x04000000) | 0x03000000;
            // 'N': the A32 instruction rounds to nearest whatever FPSCR.RMode is (VCVT fixed to float),
            // so its A64 equivalent runs with RMode forced to nearest and the rest of FPCR unchanged
            if (rm.find('N') != std::string::npos) s64.fpcr = st.fpcr & ~(3u << 22);
            for (size_t i = 0; i < a64.size(); ++i) m64.WriteValue<u32>(0x1000 + 4 * i, a64[i]);
            HaltInfo h64;
            for (size_t i = 0; i < a64.size() && h64.reason == Halt::None; ++i) h64 = c64.Step();
            std::string why;
            if (h32.reason != Halt::None || h64.reason != Halt::None) why = std::string("halt: ") + h32.what + " / " + h64.what;
            u64 mask[6][2] = {};
            if (why.empty()) {
                if (kind == 'F') {
                    const u32 nzcv = s32.fpsr >> 28;
                    const u32 a = (u32{s64.n} << 3) | (u32{s64.z} << 2) | (u32{s64.c} << 1) | s64.v;
                    if (nzcv != a) why = "nzcv";
                } else if (kind == 'S') {
                    const unsigned vi = dest >> 2, hi = (dest >> 1) & 1, sh = 32 * (dest & 1);
                    mask[vi][hi] = u64{0xFFFFFFFF} << sh;
                    const u32 got = static_cast<u32>(s32.vreg[vi][hi] >> sh), want = static_cast<u32>(s64.vreg[vi][0]);
                    if (got != want) { char b[80]; std::snprintf(b, sizeof b, "S%u %08x vs %08x", dest, got, want); why = b; }
                } else if (kind == 'Q' || kind == 'P') {
                    for (unsigned r = 0; r < (kind == 'P' ? 2u : 1u) && why.empty(); ++r) {
                        mask[r][0] = mask[r][1] = ~u64{0};
                        if (s32.vreg[r][0] != s64.vreg[r][0] || s32.vreg[r][1] != s64.vreg[r][1]) {
                            char b[120]; std::snprintf(b, sizeof b, "Q%u %016llx%016llx vs %016llx%016llx", r, (unsigned long long)s32.vreg[r][1], (unsigned long long)s32.vreg[r][0], (unsigned long long)s64.vreg[r][1], (unsigned long long)s64.vreg[r][0]); why = b;
                        }
                    }
                } else if (kind == 'd') {
                    mask[0][0] = ~u64{0};
                    if (s32.vreg[0][0] != s64.vreg[0][0]) { char b[80]; std::snprintf(b, sizeof b, "D0 %016llx vs %016llx", (unsigned long long)s32.vreg[0][0], (unsigned long long)s64.vreg[0][0]); why = b; }
                } else {
                    const unsigned vi = dest >> 1, hi = dest & 1;
                    mask[vi][hi] = ~u64{0};
                    const u64 got = s32.vreg[vi][hi], want = s64.vreg[vi][0];
                    if (got != want) { char b[80]; std::snprintf(b, sizeof b, "D%u %016llx vs %016llx", dest, (unsigned long long)got, (unsigned long long)want); why = b; }
                }
            }
            if (why.empty())
                for (int v = 0; v < 6 && why.empty(); ++v)
                    for (int h = 0; h < 2; ++h)
                        if ((s32.vreg[v][h] & ~mask[v][h]) != (st.vreg[v][h] & ~mask[v][h])) { why = "other register bits changed"; break; }
            if (why.empty() && (s32.fpsr & 0x0800009F) != (s64.fpsr & 0x0800009F)) {
                char b[80]; std::snprintf(b, sizeof b, "fpsr flags %08x vs %08x", s32.fpsr & 0x0800009F, s64.fpsr & 0x0800009F); why = b;
            }
            if (!why.empty()) {
                ++bad;
                std::printf("MISMATCH %s: %s (fpcr %08x)\n", line.c_str(), why.c_str(), st.fpcr);
                break;
            }
        }
    }
    std::printf("pairs %d, mismatching %d\n", pairs, bad);
    return bad ? 1 : 0;
}
