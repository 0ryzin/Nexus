// SPDX-License-Identifier: GPL-3.0-or-later
// Prints NEXUS's decoding of Maxwell instruction words (hex, one per line on stdin):
//   <word> <name> <form> pred=<p> rd=<r> ra=<r> rb=<r> rc=<r> cb=<index>:<offset> imm=<hex> br=<rel>
// Used by tools/shader_decode_check.py to compare against envydis.
#include <cstdio>
#include <cstdlib>

#include "gpu/shader/maxwell_isa.h"

using namespace nexus::gpu::shader;

int main() {
    static const char* forms[] = {"none", "reg", "cbuf", "imm", "imm32", "regcbuf"};
    char line[128];
    while (std::fgets(line, sizeof line, stdin)) {
        const unsigned long long w = std::strtoull(line, nullptr, 16);
        const Insn i = Decode(w);
        std::printf("%016llx %s %s pred=%s%u rd=%u ra=%u rb=%u rc=%u cb=%u:%u imm=%x br=%d\n", w, OpName(i.op), forms[static_cast<int>(i.form)],
                    i.pred_not ? "!" : "", i.pred, i.rd, i.ra, i.rb, i.rc, i.cbuf_index, i.cbuf_offset, i.imm, i.branch);
    }
    return 0;
}
