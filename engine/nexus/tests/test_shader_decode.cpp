// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Maxwell instruction decoder: known cases. Every word here was disassembled with envydis
// (envytools f102b82, -m gm107 -V sm52 -F sm60op) and the expected values are what it printed;
// the random differential against envydis is tools/shader_decode_check.py.
#include <cstdio>

#include "gpu/shader/maxwell_isa.h"

using namespace nexus::gpu::shader;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

int main() {
    // nop / exit / mov32i $r0 0x3f800000
    CHECK(Decode(0x50b0000000070f00).op == Op::NOP, "nop");
    CHECK(Decode(0xe30000000007000f).op == Op::EXIT, "exit");
    {
        const Insn i = Decode(0x0103f8000007f000);
        CHECK(i.op == Op::MOV32I && i.form == Form::Imm32 && i.rd == 0 && i.imm == 0x3f800000, "mov32i");
    }
    // fadd $r1 $r0 $r2
    {
        const Insn i = Decode(0x5c58000000270001);
        CHECK(i.op == Op::FADD && i.form == Form::Reg && i.rd == 1 && i.ra == 0 && i.rb == 2 && i.pred == 7 && !i.pred_not, "fadd reg");
    }
    // mov $r5 c3[0x14]
    {
        const Insn i = Decode(0x4c98078c00570005);
        CHECK(i.op == Op::MOV && i.form == Form::Cbuf && i.rd == 5 && i.cbuf_index == 3 && i.cbuf_offset == 0x14, "mov cbuf");
    }
    // iadd x $r1 $r2 0x7ffff (largest positive 20-bit immediate)
    {
        const Insn i = Decode(0x38107ffffff70201);
        CHECK(i.op == Op::IADD && i.form == Form::Imm && i.rd == 1 && i.ra == 2 && i.imm == 0x7ffff, "iadd imm");
    }
    // imul ... -0x5a31b: bit 56 is the immediate's sign
    {
        const Insn i = Decode(0x393802a5ce5b2a92);
        CHECK(i.op == Op::IMUL && i.form == Form::Imm && static_cast<int>(i.imm) == -0x5a31b && i.pred == 3 && i.pred_not, "imul negative imm");
    }
    // fmnmx ... 0xae7c2000: float immediates are the top 20 bits of the value
    {
        const Insn i = Decode(0x39650c2e7c26847f);
        CHECK(i.op == Op::FMNMX && i.FloatImm() == 0xae7c2000u, "fmnmx float imm %x", i.FloatImm());
    }
    // branches: targets relative to the next instruction
    {
        const Insn b = Decode(0xe24000000807000f); // at 0x8: bra 0x90
        CHECK(b.op == Op::BRA && 0x8 + 8 + b.branch == 0x90, "bra");
        const Insn s = Decode(0xe29000000a000000); // at 0x10: ssy 0xb8
        CHECK(s.op == Op::SSY && 0x10 + 8 + s.branch == 0xb8, "ssy");
        const Insn p = Decode(0xe2a0000000800000); // at 0x18: pbk 0x28
        CHECK(p.op == Op::PBK && 0x18 + 8 + p.branch == 0x28, "pbk");
        const Insn back = Decode(0xe2400fffff87000f); // at 0x8: bra 0x8, a loop on itself
        CHECK(back.op == Op::BRA && back.branch == -8, "bra backwards %d", back.branch);
    }
    // $p0 sync, $p0 brk
    CHECK(Decode(0xf0f800000000000f).op == Op::SYNC && Decode(0xf0f800000000000f).pred == 0, "sync");
    CHECK(Decode(0xe34000000000000f).op == Op::BRK, "brk");
    // isetp, ld a[0xa] (ALD), mufu rcp
    CHECK(Decode(0x5b6303800047ff07).op == Op::ISETP, "isetp");
    CHECK(Decode(0xefd87f8000a7ff00).op == Op::ALD, "ald");
    CHECK(Decode(0x5080000000470303).op == Op::MUFU, "mufu");
    // words envydis does not recognise are Invalid, never guessed
    CHECK(Decode(0xcd613e30d8f16adf).op == Op::Invalid, "unknown 1");
    CHECK(Decode(0x612e7696a6cecc1b).op == Op::Invalid, "unknown 2");
    // scheduling words: every fourth word, starting at 0
    CHECK(IsSchedulingWord(0) && !IsSchedulingWord(1) && !IsSchedulingWord(3) && IsSchedulingWord(4), "sched");
    // every Op has a name
    for (int k = 0; k < static_cast<int>(Op::Count); ++k) CHECK(OpName(static_cast<Op>(k))[0] != '?', "name %d", k);
    std::printf("shader decode: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
