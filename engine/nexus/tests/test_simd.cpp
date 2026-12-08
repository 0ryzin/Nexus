// SPDX-License-Identifier: GPL-3.0-or-later
// Executes Advanced SIMD instructions on the interpreter and compares V0, X0 and FPSR with the
// expected values from tools/simd_insn_oracle.py. Registers not named by the instruction must be
// unchanged, and the unused half of 64-bit sources is filled with junk that must not leak.
//   test_simd <vectors file>
#include <cstdio>
#include <fstream>
#include <string>

#include "cpu/a64_interp.h"

using namespace nexus;
using namespace nexus::cpu;

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    std::ifstream in(argv[1]);
    if (!in) { std::printf("cannot open %s\n", argv[1]); return 2; }
    FlatMemory mem(0x1000, 0x1000);
    Interpreter cpu(mem);
    std::string line;
    long n = 0, fails = 0;
    while (std::getline(in, line)) {
        unsigned word, fpcr, fpsr_exp;
        unsigned long long x1, nlo, nhi, mlo, mhi, dlo, dhi, v0lo, v0hi, x0;
        if (std::sscanf(line.c_str(), "%x %x %llx %llx %llx %llx %llx %llx %llx -> %llx %llx %llx %x", &word, &fpcr, &x1, &nlo, &nhi, &mlo, &mhi, &dlo, &dhi, &v0lo, &v0hi, &x0, &fpsr_exp) != 13) {
            std::printf("bad line: %s\n", line.c_str());
            return 2;
        }
        auto& s = cpu.state();
        s = State{};
        s.pc = 0x1000;
        s.fpcr = fpcr;
        s.x[1] = x1;
        s.x[0] = 0x1122334455667788ull;
        for (int r = 3; r < 32; ++r) { s.vreg[r][0] = 0xC3C3C3C3C3C3C3C3ull ^ r; s.vreg[r][1] = 0x3C3C3C3C3C3C3C3Cull ^ r; }
        s.vreg[1][0] = nlo; s.vreg[1][1] = nhi;
        s.vreg[2][0] = mlo; s.vreg[2][1] = mhi;
        s.vreg[0][0] = dlo; s.vreg[0][1] = dhi;
        mem.WriteValue<u32>(0x1000, word);
        const HaltInfo h = cpu.Step();
        ++n;
        bool others = true;
        for (int r = 3; r < 32; ++r) others &= s.vreg[r][0] == (0xC3C3C3C3C3C3C3C3ull ^ r) && s.vreg[r][1] == (0x3C3C3C3C3C3C3C3Cull ^ r);
        others &= s.vreg[1][0] == nlo && s.vreg[1][1] == nhi && s.vreg[2][0] == mlo && s.vreg[2][1] == mhi && s.x[1] == x1;
        const bool ok = h.reason == Halt::None && s.vreg[0][0] == v0lo && s.vreg[0][1] == v0hi && s.x[0] == x0 &&
                        s.fpsr == fpsr_exp && s.pc == 0x1004 && others;
        if (!ok && ++fails <= 25)
            std::printf("FAIL %s\n   got halt=%d (%s) v0=%llx:%llx x0=%llx fpsr=%x others=%d\n", line.c_str(), (int)h.reason, h.what,
                        (unsigned long long)s.vreg[0][1], (unsigned long long)s.vreg[0][0], (unsigned long long)s.x[0], s.fpsr, (int)others);
    }
    std::printf("simd: %ld instructions executed, %ld failures\n", n, fails);
    return fails ? 1 : 0;
}
