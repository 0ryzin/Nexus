// SPDX-License-Identifier: GPL-3.0-or-later
// Reads hexadecimal instruction words (one per line) and prints "<word> <class> <name>", where class
// is "ok" (decoded), "unsupported" or "undefined". tools/decode_check.py compares this with LLVM's
// AArch64 disassembler as an independent oracle for which encodings are valid.
#include <cstdio>
#include <cstdlib>

#include "cpu/a64_decode.h"

int main() {
    char line[64];
    while (std::fgets(line, sizeof line, stdin)) {
        const auto w = static_cast<nexus::u32>(std::strtoul(line, nullptr, 16));
        const auto i = nexus::cpu::Decode(w);
        const char* cls = i.op == nexus::cpu::Op::Undefined ? "undefined"
                          : i.op == nexus::cpu::Op::Unsupported ? "unsupported" : "ok";
        std::printf("%08x %s %s\n", w, cls, i.name);
    }
}
