// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS x86-64 machine-code encoder for the dynamic recompiler. Original NEXUS code written from the
// Intel SDM / AMD APM instruction encodings (REX, ModRM, SIB). Only what the back end needs; every
// form is checked byte-for-byte against LLVM's assembler (tests/test_x64_emit.cpp + tools/x64_check.py).
#pragma once
#include <cstring>
#include <vector>

#include "common/types.h"

namespace nexus::jit::x64 {

enum Reg : u8 { RAX, RCX, RDX, RBX, RSP, RBP, RSI, RDI, R8, R9, R10, R11, R12, R13, R14, R15 };

// [base + disp], or [base + (index << scale) + disp] (the index is never RSP, which stands for none)
struct Mem {
    Reg base;
    i32 disp = 0;
    Reg index = RSP;
    u8 scale = 0;
};

enum class Alu : u8 { Add = 0, Or = 1, Adc = 2, Sbb = 3, And = 4, Sub = 5, Xor = 6, Cmp = 7 };
enum class Shift : u8 { Rol = 0, Ror = 1, Shl = 4, Shr = 5, Sar = 7 };
// condition codes (the low nibble of Jcc / SETcc / CMOVcc)
enum class Cond : u8 { O = 0, NO, B, AE, E, NE, BE, A, S, NS, P, NP, L, GE, LE, G };

struct Label {
    int pos = -1;                 // bound position, or -1
    std::vector<size_t> fixups;   // rel32 fields waiting for the position
};

class Emitter {
public:
    std::vector<u8>& code() { return buf_; }
    size_t size() const { return buf_.size(); }

    // moves. w: 64-bit operation (else 32-bit, which zero-extends into the full register)
    void MovRR(Reg d, Reg s, bool w = true);
    void MovRI(Reg d, u64 imm);                       // shortest exact form
    void Load(Reg d, Mem m, unsigned bytes);          // zero-extending load of 1/2/4/8 bytes
    void LoadSx(Reg d, Mem m, unsigned bytes);        // sign-extending load of 1/2/4 bytes into 64 bits
    void Store(Mem m, Reg s, unsigned bytes);         // store the low 1/2/4/8 bytes
    void SetccM(Cond c, Mem m);                       // store 0 or 1, one byte
    void StoreImm32(Mem m, i32 imm, unsigned bytes);  // store a (sign-extended) immediate, 4 or 8 bytes
    void Lea(Reg d, Mem m);
    void Movzx8(Reg d, Reg s);                        // d = zero-extend low byte of s (32-bit form)
    void Movzx16(Reg d, Reg s);
    void Movsx(Reg d, Reg s, unsigned from_bytes);    // 64-bit d = sign-extend 1/2/4 bytes of s

    // ALU
    void AluRR(Alu op, Reg d, Reg s, bool w = true);
    void AluRI(Alu op, Reg d, i32 imm, bool w = true);
    void AluRM(Alu op, Reg d, Mem m, bool w = true);  // d op= [m]
    void AluMR(Alu op, Mem m, Reg s, bool w = true);  // [m] op= s
    void StoreImm8(Mem m, u8 imm);
    void LockCmpxchg(Mem m, Reg s, unsigned bytes);   // if [m] == RAX: [m] = s, ZF; a full barrier
    void LockXadd(Mem m, Reg s, unsigned bytes);      // s = [m] and [m] += s, in one step
    void Xchg(Mem m, Reg s, unsigned bytes);          // s = [m] and [m] = s, in one step
    void LockOrStackTop() { B(0xF0); B(0x83); B(0x0C); B(0x24); B(0); } // lock or dword [rsp], 0: a full barrier
    void AluMI(Alu op, Mem m, i32 imm, bool w = true); // [m] op= imm
    void Test(Reg a, Reg b, bool w = true);
    void TestI(Reg a, i32 imm, bool w = true);
    void Bt(Reg bits, Reg index, bool w = true);      // CF = bit `index` of `bits`
    void Not(Reg r, bool w = true);
    void Neg(Reg r, bool w = true);
    void ShiftCl(Shift op, Reg r, bool w = true);
    void ShiftI(Shift op, Reg r, u8 amount, bool w = true);
    void Imul(Reg d, Reg s, bool w = true);           // d *= s (low half)
    void ImulI(Reg d, Reg s, i32 imm, bool w = true); // d = s * imm (low half)
    void Mul(Reg s, bool w = true);                   // rdx:rax = rax * s (unsigned)
    void ImulRdx(Reg s, bool w = true);               // rdx:rax = rax * s (signed, one-operand form)
    void Bswap(Reg r, bool w = true);
    void Bsr(Reg d, Reg s, bool w = true);
    void Setcc(Cond c, Reg d);                        // low byte only
    void Cmov(Cond c, Reg d, Reg s, bool w = true);
    void Cqo();
    void Cdq();
    void Div(Reg s, bool w = true);                   // unsigned rdx:rax / s
    void Idiv(Reg s, bool w = true);                  // signed rdx:rax / s

    void Movups(unsigned d, Mem m);                   // SSE: works on every x86-64
    void MovupsStore(Mem m, unsigned s);
    // AVX, AVX2, FMA (VEX-encoded; the shortest prefix). pp: 0 none, 1 66, 2 F3, 3 F2; map: 1 0F, 2 0F38, 3 0F3A;
    // n: the first source (VEX.vvvv), 0 where the instruction has none. Registers are numbers: XMM or general.
    struct VOp { u8 pp, map, op; bool w = false, l = false; };
    void V(VOp o, unsigned d, unsigned n, unsigned m);
    void V(VOp o, unsigned d, unsigned n, Mem m);
    void VI(VOp o, unsigned d, unsigned n, unsigned m, u8 imm) { V(o, d, n, m); B(imm); }
    void VI(VOp o, unsigned d, unsigned n, Mem m, u8 imm) { V(o, d, n, m); B(imm); }

    // control flow
    void Jmp(Label& l);
    void Jcc(Cond c, Label& l);
    void Bind(Label& l);
    void CallR(Reg r);
    void JmpR(Reg r);
    void JmpM(Mem m);
    void CallM(Mem m);
    void Ret();
    void Push(Reg r);
    void Pop(Reg r);

private:
    void B(u8 v) { buf_.push_back(v); }
    void D32(u32 v) { for (int i = 0; i < 4; ++i) B(static_cast<u8>(v >> (8 * i))); }
    void Rex(bool w, unsigned reg, unsigned base, bool force = false);
    void RexM(bool w, unsigned reg, const Mem& m, bool force = false);
    void ModRR(unsigned reg, unsigned rm) { B(static_cast<u8>(0xC0 | ((reg & 7) << 3) | (rm & 7))); }
    void ModMem(unsigned reg, Mem m);
    void Rel32To(Label& l);
    void Vex(VOp o, unsigned r, unsigned x, unsigned b, unsigned n);

    std::vector<u8> buf_;
};

} // namespace nexus::jit::x64
