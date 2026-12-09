// SPDX-License-Identifier: GPL-3.0-or-later
// Executes Advanced SIMD structure loads and stores (LD1-LD4, ST1-ST4, LDnR, single-element forms,
// post-index) and compares registers, memory and the written-back base with tools/simd_mem_oracle.py.
//   test_simdmem <vectors file>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "cpu/a64_interp.h"

using namespace nexus;
using namespace nexus::cpu;

static const int kTrack[12] = {0, 1, 2, 3, 4, 5, 6, 7, 28, 29, 30, 31};
static const u64 kData = 0x1800;

static std::vector<u8> FromHex(const std::string& s) {
    std::vector<u8> v(s.size() / 2);
    for (size_t i = 0; i < v.size(); ++i) v[i] = static_cast<u8>(std::stoul(s.substr(2 * i, 2), nullptr, 16));
    return v;
}
static void LoadReg(State& s, int r, const std::string& hex) {
    const auto b = FromHex(hex);  // big-endian text of a 128-bit value
    u64 hi = 0, lo = 0;
    for (int i = 0; i < 8; ++i) { hi = (hi << 8) | b[i]; lo = (lo << 8) | b[8 + i]; }
    s.vreg[r][0] = lo; s.vreg[r][1] = hi;
}

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    std::ifstream in(argv[1]);
    if (!in) { std::printf("cannot open %s\n", argv[1]); return 2; }
    FlatMemory mem(0x1000, 0x1000);
    Interpreter cpu(mem);
    std::string line;
    long n = 0, fails = 0;
    while (std::getline(in, line)) {
        std::istringstream ss(line);
        std::string w, x1s, x2s, memhex, arrow;
        ss >> w >> x1s >> x2s >> memhex;
        std::string rin[12], rout[12], memout, x1out;
        for (auto& r : rin) ss >> r;
        ss >> arrow;
        for (auto& r : rout) ss >> r;
        ss >> memout >> x1out;
        const u32 word = static_cast<u32>(std::stoul(w, nullptr, 16));
        auto& s = cpu.state();
        s = State{};
        s.pc = 0x1000;
        s.x[1] = std::stoull(x1s, nullptr, 16);
        s.x[2] = std::stoull(x2s, nullptr, 16);
        for (int r = 0; r < 32; ++r) { s.vreg[r][0] = 0xC3C3C3C3C3C3C3C3ull ^ r; s.vreg[r][1] = 0x3C3C3C3C3C3C3C3Cull ^ r; }
        for (int k = 0; k < 12; ++k) LoadReg(s, kTrack[k], rin[k]);
        const auto m0 = FromHex(memhex);
        mem.Write(kData, m0.data(), m0.size());
        mem.WriteValue<u32>(0x1000, word);
        const HaltInfo h = cpu.Step();
        ++n;
        bool ok = h.reason == Halt::None && s.pc == 0x1004 && s.x[1] == std::stoull(x1out, nullptr, 16);
        State expect = State{};
        for (int k = 0; k < 12; ++k) LoadReg(expect, kTrack[k], rout[k]);
        for (int k = 0; k < 12; ++k) ok &= s.vreg[kTrack[k]][0] == expect.vreg[kTrack[k]][0] && s.vreg[kTrack[k]][1] == expect.vreg[kTrack[k]][1];
        for (int r = 8; r < 28; ++r) ok &= s.vreg[r][0] == (0xC3C3C3C3C3C3C3C3ull ^ r) && s.vreg[r][1] == (0x3C3C3C3C3C3C3C3Cull ^ r);
        std::vector<u8> m1(m0.size());
        mem.Read(kData, m1.data(), m1.size(), Access::Read);
        ok &= m1 == FromHex(memout);
        if (!ok && ++fails <= 10) std::printf("FAIL word %s (halt=%d %s)\n", w.c_str(), (int)h.reason, h.what);
    }
    std::printf("simdmem: %ld instructions executed, %ld failures\n", n, fails);
    return fails ? 1 : 0;
}
