// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler intermediate representation (IR). See docs/stage2/JIT.md.
//
// A Block is the translation of a run of guest instructions starting at one guest address. It is a
// list of instructions in SSA form: each instruction defines at most one value (its index), and
// operands refer to earlier instructions. Values are 64-bit host words with a type that states how
// many low bits are meaningful; I32 values are always zero-extended (as AArch64 W writes are).
//
// Guest-state access is explicit (GetX/SetX/GetSP/SetSP/GetNZCV/SetNZCV/SetPC) and happens in
// program order, so at every instruction boundary the State in memory is exactly what the
// interpreter would hold. Operations that can stop the block (memory access, interpreter fallback)
// are preceded by GuestInst markers that tell the back end which guest instruction is running, so a
// fault or a halt reports the right PC and instruction count.
#pragma once
#include <string>
#include <vector>

#include "common/types.h"
#include "cpu/a64_decode.h"
#include "jit/simd.h"

namespace nexus::jit {

enum class Ty : u8 { Void, I1, I8, I16, I32, I64 };

enum class Opc : u8 {
    // structure
    GuestInst,  // imm = guest PC, aux = index of the guest instruction in the block (0-based)
    // constants and guest state
    Const,      // imm
    GetX, SetX, // aux = register 0..30; SetX: a = value (written as 64 bits; I32 values are zero-extended)
    GetSP, SetSP,
    GetNZCV, SetNZCV, // packed NZCV in bits 3..0 (N = bit 3)
    SetPC,      // a = target
    GetV, SetV, // SIMD&FP register V[aux], 64-bit half imm (0 = bits 63:0, 1 = bits 127:64); SetV: a = value
    // integer arithmetic; type I32 or I64 (the operation width)
    Add, Sub, And, Or, Xor, AndNot /* a & ~b */, Not, Neg, Mul,
    Shl, Lshr, Ashr, Ror, // b = amount, already reduced modulo the width by the front end
    UMulHi, SMulHi,       // I64 only: high 64 bits of the 128-bit product
    UDiv, SDiv,           // AArch64 semantics: divide by zero gives 0, INT_MIN / -1 gives INT_MIN
    SExt8, SExt16, SExt32, ZExt8, ZExt16, ZExt32, // to the operation type
    // flag-producing forms: the value is the result; the NZCV of the operation is read with Nzcv(v)
    AddF, SubF, AdcF, SbcF, // AdcF/SbcF: c = carry in (I1)
    LogicF,     // a = result of a logical op: N and Z from a, C = V = 0
    Nzcv,       // a = a flag-producing instruction: its packed NZCV (I8)
    Clz, ByteSwap,        // leading zeros and the reversed bytes, at the operation width
    Crc32,      // I32: a = the sum so far, b = data; aux = log2 of its bytes, 4 more for CRC-32C
    CondHolds,  // aux = condition (0..15), a = packed NZCV: I1
    Select,     // a = condition (I1), b = if true, c = if false
    // memory: may fault (the block exits with the fault at the current GuestInst)
    Load,       // aux = log2 size (0..3), a = address; zero-extended
    Store,      // aux = log2 size, a = address, b = value
    StoreExcl,  // I64: when c is not 0, stores b at a if memory still holds what the monitor read (in one step), and says 1; else 0
    LoadPair,   // aux = log2 size (2 or 3) of each: the first of two values side by side; the instruction after it is its
    Second,     // the other one
    StorePair,  // aux = log2 size of each, a = address, b and c = values
    LoadV,      // aux = V register, or 32 / 33: a temporary of the context; a = address of 16 bytes, all or nothing
    StoreV,     // aux = V register; a = address of 16 bytes
    MoveV,      // aux = V register, imm = temporary 32 or 33
    Atomic,     // the current guest instruction, an LDADD, LDCLR, LDEOR, LDSET, SWP or CAS, in one step: a = address, b = operand (LDCLR: its
                // complement; CAS: the new value), c = CAS: what is expected. It writes its register itself, and like Interp, which it becomes
                // where the host cannot do it at once, reads and writes the State; imm as for Interp
    // state that is not a general register
    GetSpecial, // aux: 0 TPIDR_EL0, 1 TPIDRRO_EL0
    SetExcl,    // the exclusive monitor: aux = access size in bytes, a = address, b = the value read
    ClearExcl,
    ExclHolds,  // I1: the monitor holds address a and size aux
    GetField, SetField, // aux = StateField, one of the small parts of the State; SetField: a = value
    GetS, SetS, // I32: 32 bits of the SIMD&FP registers, aux = 0..127 counted from V0's lowest (AArch32's S registers and
                // the halves of its D registers)
    Fence,      // aux: kFenceLoads (earlier loads before what follows), kFenceStores, kFenceFull, or kFenceWeak: a full
                // one that only hosts with weaker ordering than x86-64 need
    // the current guest instruction, a floating-point or SIMD one, run by host SIMD code (simd.h); its V registers
    // are read and written in the State. imm as for Interp, which it becomes for inputs the host treats differently
    Simd,
    SimdIn,     // a = the instruction's general register operand
    SimdOut,    // the instruction's general register result, or its packed NZCV with bit 0 of aux
    // leaving the block / calling the interpreter
    // a part of the current guest instruction that is passed over: from here to its SkipEnd (one for all of an
    // instruction's). Values made in between are not used after it.
    SkipUnless, // a = I1: pass over unless it holds
    InterpIf,   // a = I1: if it holds, the interpreter runs the instruction (as Interp, imm too) in place of the rest
    SkipEnd,
    Interp,     // run the current guest instruction (GuestInst) on the interpreter; imm = 1 + index into
                // Block::decoded (its decoded form), or 0 to fetch and decode it again
    Exit,       // end of block: SetPC has been done; aux = 1: the State's PC (and Thumb) are a computed branch's
};

enum StateField : u8 { kFieldThumb, kFieldIt, kFieldQ, kFieldGe, kFieldFpsr, kFieldFpcr, kStateFields };

enum FenceKind : u8 { kFenceLoads = 1, kFenceStores = 2, kFenceFull = 3, kFenceWeak = 4 };

struct Inst {
    Opc op;
    Ty ty = Ty::Void;
    u8 aux = 0;
    u32 a = 0, b = 0, c = 0;   // operands (value indices)
    u64 imm = 0;
};

struct Block {
    u64 pc = 0;              // guest address of the first instruction
    u32 guest_insts = 0;     // number of guest instructions covered
    u32 interp_fallbacks = 0;
    std::vector<Inst> code;
    std::vector<cpu::Inst> decoded; // decoded forms of the interpreted instructions (see Opc::Interp)
    std::vector<SimdForm> forms;    // Simd, SimdIn and SimdOut with bit 1 of aux: imm is 1 + index into this
    bool aarch32 = false;

    u32 Emit(const Inst& i) { code.push_back(i); return static_cast<u32>(code.size() - 1); }
};

// Checks the SSA rules (operands defined earlier and producing values, types consistent, the block
// ends with Exit). Returns "" or a description of the first problem.
std::string Validate(const Block& b);
// Human-readable listing (for diagnostics and tests).
std::string Print(const Block& b);
const char* OpcName(Opc o);
bool HasValue(Opc o);
bool HasSideEffects(Opc o); // anything that must not be removed or reordered
bool MayStop(Opc o);        // may call a helper that stops the block (a fault, the interpreter)
bool WritesMemory(Opc o);
int NumOperands(Opc o);     // value operands used (a, then b, then c)

// Optimisation passes (ir_opt.cpp). Each keeps the guest-visible behaviour identical.
void FoldConstants(Block& b);       // constant folding and algebraic identities
void EliminateDeadCode(Block& b);   // removes unused pure values
void RemoveRedundantState(Block& b);// GetX after SetX/GetX of the same register within an instruction-free stretch

// Packed-NZCV truth table: (kCondTable[cond] >> nzcv) & 1 says whether the condition holds.
extern const u16 kCondTable[16];

} // namespace nexus::jit
