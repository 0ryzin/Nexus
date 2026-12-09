// SPDX-License-Identifier: GPL-3.0-or-later
// Replays tools/a32_oracle.py vectors on the A32 interpreter: one instruction word per line with
// inputs r1 r2 r3 r0 and flags, expected r0, r1 and flags (NZCVQ, GE). Lines starting with "t " are
// T32 vectors from tools/t32_oracle.py (16-bit instruction, or hw1 << 16 | hw2).
#include <cstdio>
#include <fstream>
#include <string>

#include "cpu/a32_interp.h"

using namespace nexus;
using namespace nexus::cpu;

int main(int argc, char** argv) {
    if (argc < 2) return 2;
    std::ifstream in(argv[1]);
    if (!in) return 2;
    FlatMemory mem(0x1000, 0x1000);
    A32Interpreter cpu(mem);
    std::string line;
    long n = 0, fails = 0;
    while (std::getline(in, line)) {
        unsigned w, r1, r2, r3, r0, fl, e0, e1, efl;
        const bool thumb = line.rfind("t ", 0) == 0;
        if (std::sscanf(line.c_str() + (thumb ? 2 : 0), "%x %x %x %x %x %x -> %x %x %x", &w, &r1, &r2, &r3, &r0, &fl, &e0, &e1, &efl) != 9) {
            std::printf("bad line: %s\n", line.c_str());
            return 2;
        }
        const bool wide = thumb && w > 0xFFFF;
        if (!thumb) mem.WriteValue<u32>(0x1000, w);
        else if (wide) { mem.WriteValue<u16>(0x1000, static_cast<u16>(w >> 16)); mem.WriteValue<u16>(0x1002, static_cast<u16>(w)); }
        else mem.WriteValue<u16>(0x1000, static_cast<u16>(w));
        State& s = cpu.state();
        s.pc = 0x1000;
        s.thumb = thumb;
        s.itstate = 0;
        s.x[0] = r0; s.x[1] = r1; s.x[2] = r2; s.x[3] = r3;
        s.n = fl >> 31; s.z = (fl >> 30) & 1; s.c = (fl >> 29) & 1; s.v = (fl >> 28) & 1; s.q = (fl >> 27) & 1;
        s.ge = (fl >> 16) & 15;
        const HaltInfo h = cpu.Step();
        const unsigned got_fl = (u32{s.n} << 31) | (u32{s.z} << 30) | (u32{s.c} << 29) | (u32{s.v} << 28) | (u32{s.q} << 27) | (u32{s.ge} << 16);
        ++n;
        if (h.reason != Halt::None || s.pc != (thumb && !wide ? 0x1002u : 0x1004u) || s.x[0] != e0 || s.x[1] != e1 || got_fl != efl) {
            if (++fails <= 25)
                std::printf("FAIL %s\n     got r0 %08llx r1 %08llx flags %08x pc %llx halt %d (%s)\n", line.c_str(),
                            (unsigned long long)s.x[0], (unsigned long long)s.x[1], got_fl, (unsigned long long)s.pc, (int)h.reason, h.what);
        }
    }
    std::printf("a32/t32: %ld vectors, %ld failures\n", n, fails);
    return fails ? 1 : 0;
}
