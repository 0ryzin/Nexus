// SPDX-License-Identifier: GPL-3.0-or-later
// Runs a flat AArch32 program image on the NEXUS A32 interpreter with the two Linux system calls
// a self-contained test program needs: write(1, buf, n) (r7 = 4) copies guest memory to stdout and
// exit (r7 = 1) ends the run. The same image, linked as a static Linux executable, runs under
// another implementation (qemu-arm in tools/a32_qemu_check.py); the two outputs are compared.
//   a32_flat_run <image.bin> <load address hex> <entry hex> <thumb 0|1> [memory size hex]
// Exit status: the program's exit code, or 2 if the interpreter halted on anything else (reported
// on stderr with the PC and the reason).
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "cpu/a32_interp.h"

using namespace nexus;
using namespace nexus::cpu;

int main(int argc, char** argv) {
    if (argc < 5) {
        std::fprintf(stderr, "usage: a32_flat_run <image.bin> <load hex> <entry hex> <thumb 0|1> [memory size hex]\n");
        return 2;
    }
    std::FILE* f = std::fopen(argv[1], "rb");
    if (!f) { std::perror(argv[1]); return 2; }
    std::vector<u8> image;
    for (int c; (c = std::fgetc(f)) != EOF;) image.push_back(static_cast<u8>(c));
    std::fclose(f);
    const u64 load = std::strtoull(argv[2], nullptr, 16), entry = std::strtoull(argv[3], nullptr, 16);
    const bool thumb = std::atoi(argv[4]) != 0;
    const size_t size = argc > 5 ? std::strtoull(argv[5], nullptr, 16) : image.size() + 0x10000;
    if (size < image.size()) { std::fprintf(stderr, "memory smaller than the image\n"); return 2; }
    FlatMemory mem(load, size);
    if (mem.Write(load, image.data(), image.size()) != MemFault::None) return 2;
    A32Interpreter cpu(mem);
    State& s = cpu.state();
    s.pc = entry;
    s.thumb = thumb;
    for (;;) {
        const HaltInfo h = cpu.Run(1u << 30);
        if (h.reason == Halt::Svc) {
            const u32 nr = static_cast<u32>(s.x[7]);
            if (nr == 4 && static_cast<u32>(s.x[0]) == 1) {
                std::vector<u8> out(static_cast<u32>(s.x[2]));
                if (mem.Read(static_cast<u32>(s.x[1]), out.data(), out.size(), Access::Read) != MemFault::None) {
                    std::fprintf(stderr, "write(): buffer not in memory\n");
                    return 2;
                }
                std::fwrite(out.data(), 1, out.size(), stdout);
                s.x[0] = out.size();
                continue;
            }
            if (nr == 1) return static_cast<int>(s.x[0] & 0xFF);
            std::fprintf(stderr, "unsupported system call %u at pc %08llx\n", nr, static_cast<unsigned long long>(s.pc));
            return 2;
        }
        std::fprintf(stderr, "halt %d at pc %08llx word %08x: %s\n", static_cast<int>(h.reason), static_cast<unsigned long long>(s.pc), h.word, h.what);
        return 2;
    }
}
