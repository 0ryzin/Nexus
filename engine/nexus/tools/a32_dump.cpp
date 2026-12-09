// SPDX-License-Identifier: GPL-3.0-or-later
// Reads A32 instruction words (hex, one per line) and prints "<word> <class> <name>" for each, using
// the AArch32 interpreter's side-effect-free classification. Used by a32_decode_check.py.
// With -t the values are T32 instructions (16-bit: the halfword; 32-bit: hw1 << 16 | hw2), used by
// t32_decode_check.py.
#include <cstdio>
#include <cstdlib>
#include <string>

#include "cpu/a32_interp.h"

int main(int argc, char** argv) {
    const bool thumb = argc > 1 && std::string(argv[1]) == "-t";
    char line[64];
    while (std::fgets(line, sizeof line, stdin)) {
        const auto w = static_cast<nexus::u32>(std::strtoul(line, nullptr, 16));
        const auto h = thumb ? nexus::cpu::A32Interpreter::ClassifyThumb(w) : nexus::cpu::A32Interpreter::ClassifyArm(w);
        const char* cls = h.reason == nexus::cpu::Halt::None ? "ok" : h.reason == nexus::cpu::Halt::Undefined ? (std::string(h.what) == "unpredictable" ? "unpredictable" : "undefined") : h.reason == nexus::cpu::Halt::Svc ? "ok" : h.reason == nexus::cpu::Halt::Brk ? "ok" : "unsupported";
        std::printf("%08x %s %s\n", w, cls, h.what);
    }
}
