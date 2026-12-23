// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS AArch64 machine-code encoder for the dynamic recompiler's ARM64 back end. Original NEXUS code
// written from the instruction encodings in the Arm Architecture Reference Manual (DDI 0487). Only what
// the back end needs; every form is checked against LLVM's assembler (tools/a64_dump.cpp, a64_check.py).
#pragma once
#include <vector>

#include "common/types.h"

namespace nexus::jit::a64 {

// X0..X30; 31 is XZR or SP, as each instruction says
using Reg = u8;
constexpr Reg ZR = 31, SP = 31;

enum class Cond : u8 { EQ = 0, NE, CS, CC, MI, PL, VS, VC, HI, LS, GE, LT, GT, LE, AL };
enum class Logic : u8 { And = 0, Orr = 1, Eor = 2, Ands = 3 };
enum class Shift : u8 { Lsl = 0, Lsr = 1, Asr = 2, Ror = 3 };

struct Label {
    int pos = -1;               // bound position (in instructions), or -1
    std::vector<u32> fixups;    // branches waiting for it
};

// A logical immediate's N:immr:imms (13 bits), or -1 when `v` has none.
int EncodeBitmask(u64 v, bool w64);
// Whether `v` fits ADD/SUB's immediate (12 bits, or 12 bits shifted left by 12).
inline bool FitsAdd(u64 v) { return v < 0x1000 || (!(v & 0xFFF) && v < 0x1000000); }

class Emitter {
public:
    std::vector<u32>& code() { return buf_; }
    size_t size() const { return buf_.size(); } // instructions

    // w: 64-bit operation (else 32-bit, which zero-extends into the full register)
    void MovRR(Reg d, Reg s, bool w = true) { Logical(Logic::Orr, d, ZR, s, w); } // not for SP
    void MovRI(Reg d, u64 imm);                                                   // shortest of movz/movn/orr/movk
    void AddSub(bool sub, bool flags, Reg d, Reg n, Reg m, bool w = true, Shift sh = Shift::Lsl, unsigned amount = 0);
    void AddSubImm(bool sub, bool flags, Reg d, Reg n, u32 imm, bool w = true);   // FitsAdd(imm); 31 = SP (d: ZR with flags)
    void AdcSbc(bool sub, bool flags, Reg d, Reg n, Reg m, bool w = true);
    void Logical(Logic op, Reg d, Reg n, Reg m, bool w = true, bool invert = false, Shift sh = Shift::Lsl, unsigned amount = 0);
    bool LogicalImm(Logic op, Reg d, Reg n, u64 imm, bool w = true);              // false: no encoding, nothing emitted
    void ShiftV(Shift op, Reg d, Reg n, Reg m, bool w = true);
    void ShiftI(Shift op, Reg d, Reg n, unsigned amount, bool w = true);          // amount < width
    void Ubfx(Reg d, Reg n, unsigned lsb, unsigned width, bool w = true);
    void Sbfx(Reg d, Reg n, unsigned lsb, unsigned width, bool w = true);
    void Mul(Reg d, Reg n, Reg m, bool w = true);
    void Mulh(bool is_signed, Reg d, Reg n, Reg m);
    void Div(bool is_signed, Reg d, Reg n, Reg m, bool w = true);
    void Csel(Reg d, Reg n, Reg m, Cond c, bool w = true);
    void ReadNzcv(Reg d);   // MRS d, NZCV (bits 31..28)
    void WriteNzcv(Reg s);

    // log2 = access size; the offset is a multiple of the size, below 4096 of them; loads zero-extend
    void Load(Reg t, Reg base, u32 off, unsigned log2);
    void Store(Reg t, Reg base, u32 off, unsigned log2);
    void LoadR(Reg t, Reg base, Reg index, unsigned log2);  // [base, index]
    void StoreR(Reg t, Reg base, Reg index, unsigned log2);
    void Ldp(Reg t, Reg t2, Reg base, i32 off);             // 64-bit pair, off a multiple of 8 in -512..504
    void Stp(Reg t, Reg t2, Reg base, i32 off);
    void LoadStorePair(bool load, unsigned log2, Reg t, Reg t2, Reg base) { // 32-bit (log2 = 2, zero-extended) or 64-bit
        I((log2 == 3 ? 0xA9000000u : 0x29000000u) | (load ? 1u << 22 : 0) | u32{t2} << 10 | u32{base} << 5 | t);
    }
    void StpPre(Reg t, Reg t2, Reg base, i32 off);          // [base, off]!
    void LdpPost(Reg t, Reg t2, Reg base, i32 off);         // [base], off

    void LoadQ(Reg t, Reg base, u32 off) { I(0x3DC00000u | (off >> 4) << 10 | u32{base} << 5 | t); }  // 128 bits, off a multiple of 16 below 65536
    void StoreQ(Reg t, Reg base, u32 off) { I(0x3D800000u | (off >> 4) << 10 | u32{base} << 5 | t); }
    // an S, D or Q register (`bytes` 4, 8, 16), off a multiple of them below 4096 of them
    void FpLoadStore(bool load, Reg t, Reg base, u32 off, unsigned bytes) {
        const u32 op = bytes == 4 ? 0xBD000000u : bytes == 8 ? 0xFD000000u : 0x3D800000u;
        I(op | (load ? 1u << 22 : 0) | (off / bytes) << 10 | u32{base} << 5 | t);
    }
    void WriteFpcr(Reg s) { I(0xD51B4400u | s); }
    void LoadQR(Reg t, Reg base, Reg index) { I(0x3CE06800u | u32{index} << 16 | u32{base} << 5 | t); }
    void StoreQR(Reg t, Reg base, Reg index) { I(0x3CA06800u | u32{index} << 16 | u32{base} << 5 | t); }
    void Clz(Reg d, Reg n, bool w) { I(0x5AC01000u | (w ? 1u << 31 : 0u) | u32{n} << 5 | d); }
    void Rev(Reg d, Reg n, bool w) { I((w ? 0xDAC00C00u : 0x5AC00800u) | u32{n} << 5 | d); }
    void Ldaxr(Reg t, Reg base, unsigned log2) { I(0x085FFC00u | log2 << 30 | u32{base} << 5 | t); }
    void Stlxr(Reg failed, Reg t, Reg base, unsigned log2) { I(0x0800FC00u | log2 << 30 | u32{failed} << 16 | u32{base} << 5 | t); }
    void DmbIsh() { I(0xD5033BBFu); }
    void DmbIshLd() { I(0xD50339BFu); }
    void DmbIshSt() { I(0xD5033ABFu); }
    void Word(u32 v) { I(v); }                              // an instruction encoded elsewhere

    void B(Label& l);
    void Bcond(Cond c, Label& l);
    void Cbz(bool nonzero, Reg r, Label& l, bool w = true);
    void Bind(Label& l);
    void Blr(Reg r) { I(0xD63F0000u | u32{r} << 5); }
    void Br(Reg r) { I(0xD61F0000u | u32{r} << 5); }
    void Ret() { I(0xD65F03C0u); }
    // false when a branch did not reach its target
    bool ok() const { return ok_; }

private:
    void I(u32 v) { buf_.push_back(v); }
    void Branch(u32 op, Label& l);
    void Fix(u32 at, int target);
    std::vector<u32> buf_;
    bool ok_ = true;
};

} // namespace nexus::jit::a64
