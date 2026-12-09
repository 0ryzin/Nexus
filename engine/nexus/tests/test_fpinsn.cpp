// SPDX-License-Identifier: GPL-3.0-or-later
// Executes scalar floating-point instructions on the interpreter and compares the whole visible
// result with tools/fp_insn_oracle.py: instruction words from LLVM's assembler, expected V0/X0/NZCV/
// FPSR from the exact-rational oracle. Also checks that unused register bits are never read and that
// results clear the upper bits of the destination vector register.
//   test_fpinsn <vectors file>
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
    cpu.features.fp16 = true; // the oracle vectors include FEAT_FP16 arithmetic (optional, off by default)
    std::string line;
    long n = 0, fails = 0;
    while (std::getline(in, line)) {
        unsigned word, fpcr, nzcv, nz_exp, fpsr_exp;
        unsigned long long v1, v2, v3, x1, junk, v0lo, v0hi, x0;
        if (std::sscanf(line.c_str(), "%x %x %x %llx %llx %llx %llx %llx -> %llx %llx %llx %x %x", &word, &fpcr, &nzcv, &v1, &v2, &v3, &x1, &junk, &v0lo, &v0hi, &x0, &nz_exp, &fpsr_exp) != 13) {
            std::printf("bad line: %s\n", line.c_str());
            return 2;
        }
        auto& s = cpu.state();
        s = State{};
        s.pc = 0x1000;
        s.fpcr = fpcr;
        s.n = nzcv & 8; s.z = nzcv & 4; s.c = nzcv & 2; s.v = nzcv & 1;
        s.x[1] = x1;
        s.x[0] = 0x1122334455667788ull;
        for (int r = 0; r < 32; ++r) { s.vreg[r][0] = 0xA5A5A5A5A5A5A5A5ull; s.vreg[r][1] = 0x5A5A5A5A5A5A5A5Aull; }
        s.vreg[1][0] = v1; s.vreg[1][1] = junk;
        s.vreg[2][0] = v2; s.vreg[2][1] = junk;
        s.vreg[3][0] = v3; s.vreg[3][1] = junk;
        mem.WriteValue<u32>(0x1000, word);
        const HaltInfo h = cpu.Step();
        ++n;
        const unsigned nz_got = (s.n << 3) | (s.z << 2) | (s.c << 1) | s.v;
        const bool ok = h.reason == Halt::None && s.vreg[0][0] == v0lo && s.vreg[0][1] == v0hi && s.x[0] == x0 &&
                        nz_got == nz_exp && s.fpsr == fpsr_exp && s.pc == 0x1004;
        if (!ok && ++fails <= 25)
            std::printf("FAIL %s\n   got halt=%d (%s) v0=%llx:%llx x0=%llx nzcv=%x fpsr=%x, expected v0=%llx:%llx x0=%llx nzcv=%x fpsr=%x\n",
                        line.c_str(), (int)h.reason, h.what, (unsigned long long)s.vreg[0][1], (unsigned long long)s.vreg[0][0],
                        (unsigned long long)s.x[0], nz_got, s.fpsr, v0hi, v0lo, x0, nz_exp, fpsr_exp);
    }
    std::printf("fpinsn: %ld instructions executed, %ld failures\n", n, fails);
    return fails ? 1 : 0;
}
