// SPDX-License-Identifier: GPL-3.0-or-later
// Runs a flat AArch64 program image on NEXUS's interpreter or its recompiler, with the two Linux system calls a
// self-contained test program needs: write (x8 = 64) copies guest memory to stdout, exit (x8 = 93) ends the run. The
// same image runs as a static Linux executable under QEMU (tools/a64_qemu_check.py), and the outputs are compared.
//   a64_flat_run <interp|jit> <image.bin> <load address hex>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "cpu/a64_interp.h"
#include "jit/jit.h"

using namespace nexus;
using namespace nexus::cpu;

template <class Cpu>
static int Run(Cpu& cpu, FlatMemory& mem, u64 entry) {
    State& s = cpu.state();
    s.pc = entry;
    for (;;) {
        const HaltInfo h = cpu.Run(1u << 30);
        if (h.reason == Halt::Svc && s.x[8] == 93) return static_cast<int>(s.x[0] & 0xFF);
        if (h.reason == Halt::Svc && s.x[8] == 64) {
            std::vector<u8> out(s.x[2]);
            if (mem.Read(s.x[1], out.data(), out.size(), Access::Read) != MemFault::None) return 2;
            std::fwrite(out.data(), 1, out.size(), stdout);
            s.x[0] = out.size();
            continue;
        }
        std::fprintf(stderr, "halt %d at pc %08llx word %08x: %s\n", static_cast<int>(h.reason), static_cast<unsigned long long>(s.pc), h.word, h.what ? h.what : "");
        return 2;
    }
}

int main(int argc, char** argv) {
    if (argc < 4) { std::fprintf(stderr, "usage: a64_flat_run <interp|jit> <image.bin> <load hex>\n"); return 2; }
    std::FILE* f = std::fopen(argv[2], "rb");
    if (!f) { std::perror(argv[2]); return 2; }
    std::vector<u8> image;
    for (int c; (c = std::fgetc(f)) != EOF;) image.push_back(static_cast<u8>(c));
    std::fclose(f);
    const u64 load = std::strtoull(argv[3], nullptr, 16);
    FlatMemory mem(load, image.size() + 0x10000);
    if (mem.Write(load, image.data(), image.size()) != MemFault::None) return 2;
    if (!std::strcmp(argv[1], "jit")) {
        if (!jit::Jit::HostSupported()) return 77;
        jit::JitOptions o;
        o.translate.a78c = true;
        jit::Jit j(mem, o);
        return Run(j, mem, load);
    }
    Interpreter cpu(mem);
    cpu.features = {.a78c = true, .fp16 = true};
    return Run(cpu, mem, load);
}
