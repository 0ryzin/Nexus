// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Maxwell (GM20B, Tegra X1) shader instruction set: decoding. Original NEXUS code.
//
// Maxwell shader code is a sequence of 64-bit words in groups of four: a scheduling-control word
// followed by three instructions. Instruction words are identified by their top 13-16 bits; the
// operand fields sit at fixed positions shared by most instructions (destination register bits
// 7:0, first source 15:8, second source 27:20 or a constant-buffer reference or an immediate,
// third source 46:39, guard predicate 18:16 with 19 negating it).
//
// The opcode map (which top bits select which instruction and operand form) is hardware fact; NEXUS
// records it in its own table (maxwell_decode.cpp) and checks it against envytools' disassembler
// envydis (MIT, built only as an external test reference, see docs/stage2/SHADERS.md and
// tools/shader_decode_check.py). Instruction names are NVIDIA's SASS mnemonics as used in the
// CUDA binary utilities documentation.
#pragma once
#include <cstdint>

#include "common/types.h"

namespace nexus::gpu::shader {

// Instructions (SASS names). The order has no meaning.
enum class Op : u16 {
    Invalid,
    // floating point
    FADD, FADD32I, FMUL, FMUL32I, FFMA, FFMA32I, FMNMX, FSET, FSETP, FCMP, FCHK, FSWZADD, MUFU, RRO,
    DADD, DMUL, DFMA, DMNMX, DSET, DSETP,
    HADD2, HADD2_32I, HMUL2, HMUL2_32I, HFMA2, HFMA2_32I, HSET2, HSETP2,
    // conversion
    F2F, F2I, I2F, I2I,
    // integer
    IADD, IADD3, IADD32I, IMUL, IMUL32I, IMAD, IMAD32I, IMADSP, IMNMX, ISCADD, ISCADD32I, ISET, ISETP, ICMP,
    XMAD, LEA, LEA_HI, SHL, SHR, SHF_L, SHF_R, LOP, LOP32I, LOP3, BFE, BFI, POPC, FLO, PRMT, SEL, IDP, VABSDIFF,
    VABSDIFF4, VADD, VMAD, VMNMX, VSET, VSETP, VSHL, VSHR,
    // moves, predicates, special registers
    MOV, MOV32I, S2R, CS2R, P2R, R2P, CSET, CSETP, PSET, PSETP, VOTE, SHFL, LEPC, R2B, B2R,
    // memory
    ALD, AST, IPA, AL2P, LDC, LD, ST, LDG, STG, LDL, STL, LDS, STS, ATOM, ATOM_CAS, ATOMS, ATOMS_CAS, RED,
    SULD, SUST, SURED, SUATOM, CCTL, CCTLL, CCTLT, ISBERD, PIXLD, OUT, MEMBAR, STP,
    // textures
    TEX, TEX_B, TEXS, TLD, TLD_B, TLDS, TLD4, TLD4_B, TLD4S, TXQ, TXQ_B, TXD, TXD_B, TMML, TMML_B, TXA,
    // control
    BRA, BRX, JMP, JMX, CAL, JCAL, RET, EXIT, KIL, SSY, SYNC, PBK, BRK, PCNT, CONT, PRET, PLONGJMP, LONGJMP,
    PEXIT, BPT, NOP, DEPBAR, BAR, IDE, RAM, SAM, RTT, SETCRSPTR, GETCRSPTR, SETLMEMBASE, GETLMEMBASE,
    Count,
};

// How the second source operand (B) is given.
enum class Form : u8 {
    None,
    Reg,     // B register (27:20); C register (46:39) where the instruction has one
    Cbuf,    // B from constant buffer: index 38:34, byte offset (33:20) * 4; C register
    Imm,     // B immediate: 19 bits (38:20) and bit 56 (sign or the float's top bit)
    Imm32,   // 32-bit immediate (51:20)
    RegCbuf, // B register (46:39), C from constant buffer (three-source instructions)
};

const char* OpName(Op op);

// Operands as fields; which ones an instruction uses depends on the instruction.
struct Insn {
    u64 raw = 0;
    Op op = Op::Invalid;
    Form form = Form::None;
    u8 pred = 7;          // guard predicate (7 = PT, always)
    bool pred_not = false;
    u8 rd = 0, ra = 0, rb = 0, rc = 0; // registers (255 = RZ)
    u8 cbuf_index = 0;
    u32 cbuf_offset = 0;  // bytes
    u32 imm = 0;          // as encoded: 20-bit field sign-extended, or 32 bits
    i32 branch = 0;       // branch target relative to the next instruction (bytes)

    u32 Bits(unsigned lo, unsigned n) const { return static_cast<u32>((raw >> lo) & ((n >= 32) ? 0xFFFFFFFFull : ((1ull << n) - 1))); }
    bool Bit(unsigned b) const { return (raw >> b) & 1; }
    // The 20-bit immediate of Form::Imm as the float it encodes (its top 20 bits).
    u32 FloatImm() const { return static_cast<u32>((Bits(20, 19) | (Bit(56) << 19)) << 12); }
};

Insn Decode(u64 raw);

// The scheduling word of a group: three 21-bit fields, one per instruction (stall cycles 3:0,
// yield 4, write barrier 7:5, read barrier 10:8, wait mask 16:11, reuse 20:17).
inline bool IsSchedulingWord(u32 index_in_program) { return index_in_program % 4 == 0; }

} // namespace nexus::gpu::shader
