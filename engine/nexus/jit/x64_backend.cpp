// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler x86-64 back end (see x64_backend.h).
//
// Version 1 keeps every IR value in a stack slot and computes each operation in RAX/RCX/RDX: simple
// enough to check exhaustively against the interpreter; register allocation is a later pass.
// Frame: RBX = guest State*, R12 = JitContext*; slots start above the 32-byte shadow area that the
// Windows x64 convention requires (harmless on System V). Only caller-saved scratch registers
// (RAX, RCX, RDX, R8-R11) and the pushed callee-saved RBX/RBP/R12-R15 are touched, so RSI/RDI
// (callee-saved on Windows) are never used except as System V argument registers.
#include "jit/x64_backend.h"

#include <cstddef>

namespace nexus::jit {

namespace {
using namespace x64;
using cpu::State;

#if defined(_WIN32)
constexpr Reg kArg[4] = {RCX, RDX, R8, R9};
#else
constexpr Reg kArg[4] = {RDI, RSI, RDX, RCX};
#endif
constexpr i32 kShadow = 32;

i32 XOff(unsigned r) { return static_cast<i32>(offsetof(State, x) + 8 * r); }
constexpr i32 kSpOff = static_cast<i32>(offsetof(State, sp));
i32 VOff(unsigned r, u64 half) { return static_cast<i32>(offsetof(State, vreg) + 16 * r + 8 * half); }
constexpr i32 kPcOff = static_cast<i32>(offsetof(State, pc));
constexpr i32 kNOff = static_cast<i32>(offsetof(State, n));
constexpr i32 kZOff = static_cast<i32>(offsetof(State, z));
constexpr i32 kCOff = static_cast<i32>(offsetof(State, c));
constexpr i32 kVOff = static_cast<i32>(offsetof(State, v));
constexpr i32 kCurPc = static_cast<i32>(offsetof(JitContext, cur_pc));
constexpr i32 kStop = static_cast<i32>(offsetof(JitContext, stop));
constexpr i32 kCurInst = static_cast<i32>(offsetof(JitContext, cur_inst));
constexpr i32 kTlbRead = static_cast<i32>(offsetof(JitContext, tlb_read));
constexpr i32 kTlbWrite = static_cast<i32>(offsetof(JitContext, tlb_write));
constexpr i32 kCodeWritten = static_cast<i32>(offsetof(JitContext, code_written));

// Linear-scan register assignment over one block. A value lives from its definition to its last
// use. Values live across a possible helper call (Load/Store slow path, Interp) need a callee-saved
// register (RBP, R13-R15; pushed by the prologue); others may also use R10/R11, which no scratch
// sequence touches. Values that get no register stay in their stack slot.
constexpr Reg kNoReg = static_cast<Reg>(0xFF);
std::vector<Reg> AssignRegisters(const Block& blk) {
    const u32 n = static_cast<u32>(blk.code.size());
    std::vector<u32> last(n, 0);
    for (u32 i = 0; i < n; ++i) {
        const Inst& x = blk.code[i];
        const u32 ops[3] = {x.a, x.b, x.c};
        for (int k = 0; k < NumOperands(x.op); ++k) last[ops[k]] = i;
    }
    std::vector<u32> calls; // positions of instructions that may call a helper
    for (u32 i = 0; i < n; ++i) {
        const Opc o = blk.code[i].op;
        if (o == Opc::Load || o == Opc::Store || o == Opc::Interp) calls.push_back(i);
    }
    auto crosses_call = [&](u32 def, u32 end) {
        for (u32 c : calls) if (c > def && c < end) return true; // used after a call that runs while it is live
        return false;
    };
    std::vector<Reg> loc(n, kNoReg);
    const Reg saved[] = {RBP, R13, R14, R15}, scratch[] = {R10, R11};
    std::vector<std::pair<u32, Reg>> active; // (last use, register)
    std::vector<Reg> free_saved(std::begin(saved), std::end(saved)), free_scratch(std::begin(scratch), std::end(scratch));
    for (u32 i = 0; i < n; ++i) {
        // release registers whose value is dead before this instruction defines a new one
        for (size_t k = 0; k < active.size();) {
            if (active[k].first < i) {
                const Reg r = active[k].second;
                (r == R10 || r == R11 ? free_scratch : free_saved).push_back(r);
                active.erase(active.begin() + static_cast<long>(k));
            } else ++k;
        }
        const Inst& x = blk.code[i];
        if (!HasValue(x.op) || last[i] <= i) continue; // no value, or never used
        const bool call = crosses_call(i, last[i]);
        Reg r = kNoReg;
        if (!call && !free_scratch.empty()) { r = free_scratch.back(); free_scratch.pop_back(); }
        else if (!free_saved.empty()) { r = free_saved.back(); free_saved.pop_back(); }
        if (r == kNoReg) continue;
        loc[i] = r;
        active.push_back({last[i], r});
    }
    return loc;
}

struct Gen {
    const Block& b;
    const Helpers& h;
    Emitter& e;
    std::vector<Reg> loc;
    Mem Slot(u32 v) const { return Mem{RSP, kShadow + 16 * static_cast<i32>(v)}; }
    Mem Aux(u32 v) const { return Mem{RSP, kShadow + 16 * static_cast<i32>(v) + 8}; }
    void Ld(Reg r, u32 v) { if (loc[v] != kNoReg) { if (loc[v] != r) e.MovRR(r, loc[v]); } else e.Load(r, Slot(v), 8); }
    void St(u32 v, Reg r) { if (loc[v] != kNoReg) { if (loc[v] != r) e.MovRR(loc[v], r); } else e.Store(Slot(v), r, 8); }

    // packs the x86 flags of the last arithmetic op into an ARM NZCV nibble in ECX (RDX, R8, R9 clobbered)
    void PackFlags(bool carry_is_cf, bool logic) {
        e.Setcc(Cond::S, RCX);
        e.Setcc(Cond::E, RDX);
        if (!logic) {
            e.Setcc(carry_is_cf ? Cond::B : Cond::AE, R8);
            e.Setcc(Cond::O, R9);
        }
        e.Movzx8(RCX, RCX); e.ShiftI(Shift::Shl, RCX, 3, false);
        e.Movzx8(RDX, RDX); e.ShiftI(Shift::Shl, RDX, 2, false);
        e.AluRR(Alu::Or, RCX, RDX, false);
        if (!logic) {
            e.Movzx8(R8, R8); e.ShiftI(Shift::Shl, R8, 1, false);
            e.AluRR(Alu::Or, RCX, R8, false);
            e.Movzx8(R9, R9);
            e.AluRR(Alu::Or, RCX, R9, false);
        }
    }
    void Call(const void* fn) {
        e.MovRI(RAX, reinterpret_cast<u64>(fn));
        e.CallR(RAX);
    }
};
} // namespace

std::string CompileX64(const Block& blk, const Helpers& helpers, Emitter& e) {
    Gen g{blk, helpers, e, AssignRegisters(blk)};
    const u32 nvals = static_cast<u32>(blk.code.size());
    // frame: 6 pushes + return address = 56 bytes; keep RSP 16-byte aligned at calls
    i64 frame = kShadow + 16 * static_cast<i64>(nvals);
    frame += (16 - ((56 + frame) % 16)) % 16;
    if (frame > (64 << 20)) return "block too large";

    for (Reg r : {RBP, RBX, R12, R13, R14, R15}) e.Push(r);
    // grow the stack a page at a time so Windows' guard page (and Linux's stack growth) see each page
    i64 left = frame;
    while (left > 4096) { e.AluRI(Alu::Sub, RSP, 4096); e.Store(Mem{RSP, 0}, RAX, 8); left -= 4096; }
    e.AluRI(Alu::Sub, RSP, static_cast<i32>(left));
    e.MovRR(RBX, kArg[0]);
    e.MovRR(R12, kArg[1]);

    Label epilogue;
    std::vector<Label> stop_at(blk.guest_insts + 1), interp_stop_at(blk.guest_insts + 1);
    std::vector<Label> smc_at(blk.guest_insts + 1);
    std::vector<u64> smc_pc(blk.guest_insts + 1, 0);
    std::vector<bool> used_stop(blk.guest_insts + 1, false), used_interp(blk.guest_insts + 1, false), used_smc(blk.guest_insts + 1, false);
    u32 cur = 0;
    u64 cur_pc = blk.pc;
    bool wrote = false; // the current guest instruction stores (natively or through the interpreter)

    for (u32 i = 0; i < nvals; ++i) {
        const Inst& x = blk.code[i];
        const bool w = x.ty != Ty::I32;
        switch (x.op) {
        case Opc::GuestInst:
            if (wrote) { // self-modifying code: if the previous instruction wrote translated code, leave here
                e.Load(RCX, Mem{R12, kCodeWritten}, 1);
                e.Test(RCX, RCX, false);
                e.Jcc(Cond::NE, smc_at[x.aux]);
                used_smc[x.aux] = true;
                smc_pc[x.aux] = x.imm;
                wrote = false;
            }
            cur = x.aux; cur_pc = x.imm;
            break;
        case Opc::Const: e.MovRI(RAX, x.imm); g.St(i, RAX); break;
        case Opc::GetX: e.Load(RAX, Mem{RBX, XOff(x.aux)}, 8); g.St(i, RAX); break;
        case Opc::SetX: g.Ld(RAX, x.a); e.Store(Mem{RBX, XOff(x.aux)}, RAX, 8); break;
        case Opc::GetSP: e.Load(RAX, Mem{RBX, kSpOff}, 8); g.St(i, RAX); break;
        case Opc::GetV: e.Load(RAX, Mem{RBX, VOff(x.aux, x.imm)}, 8); g.St(i, RAX); break;
        case Opc::SetV: g.Ld(RAX, x.a); e.Store(Mem{RBX, VOff(x.aux, x.imm)}, RAX, 8); break;
        case Opc::SetSP: g.Ld(RAX, x.a); e.Store(Mem{RBX, kSpOff}, RAX, 8); break;
        case Opc::SetPC: g.Ld(RAX, x.a); e.Store(Mem{RBX, kPcOff}, RAX, 8); break;
        case Opc::GetNZCV:
            e.Load(RAX, Mem{RBX, kNOff}, 1); e.ShiftI(Shift::Shl, RAX, 3, false);
            e.Load(RCX, Mem{RBX, kZOff}, 1); e.ShiftI(Shift::Shl, RCX, 2, false); e.AluRR(Alu::Or, RAX, RCX, false);
            e.Load(RCX, Mem{RBX, kCOff}, 1); e.ShiftI(Shift::Shl, RCX, 1, false); e.AluRR(Alu::Or, RAX, RCX, false);
            e.Load(RCX, Mem{RBX, kVOff}, 1); e.AluRR(Alu::Or, RAX, RCX, false);
            g.St(i, RAX);
            break;
        case Opc::SetNZCV: {
            g.Ld(RAX, x.a);
            const i32 offs[4] = {kVOff, kCOff, kZOff, kNOff};
            for (int k = 0; k < 4; ++k) {
                e.MovRR(RCX, RAX, false);
                if (k) e.ShiftI(Shift::Shr, RCX, static_cast<u8>(k), false);
                e.AluRI(Alu::And, RCX, 1, false);
                e.Store(Mem{RBX, offs[k]}, RCX, 1);
            }
            break;
        }
        case Opc::Add: case Opc::Sub: case Opc::And: case Opc::Or: case Opc::Xor: {
            static const Alu map[] = {Alu::Add, Alu::Sub, Alu::And, Alu::Or, Alu::Xor};
            g.Ld(RAX, x.a); g.Ld(RCX, x.b);
            e.AluRR(map[static_cast<int>(x.op) - static_cast<int>(Opc::Add)], RAX, RCX, w);
            g.St(i, RAX);
            break;
        }
        case Opc::AndNot: g.Ld(RAX, x.a); g.Ld(RCX, x.b); e.Not(RCX, w); e.AluRR(Alu::And, RAX, RCX, w); g.St(i, RAX); break;
        case Opc::Not: g.Ld(RAX, x.a); e.Not(RAX, w); if (!w) e.MovRR(RAX, RAX, false); g.St(i, RAX); break;
        case Opc::Neg: g.Ld(RAX, x.a); e.Neg(RAX, w); g.St(i, RAX); break;
        case Opc::Mul: g.Ld(RAX, x.a); g.Ld(RCX, x.b); e.Imul(RAX, RCX, w); g.St(i, RAX); break;
        case Opc::Shl: case Opc::Lshr: case Opc::Ashr: case Opc::Ror: {
            static const Shift map[] = {Shift::Shl, Shift::Shr, Shift::Sar, Shift::Ror};
            g.Ld(RAX, x.a); g.Ld(RCX, x.b);
            e.ShiftCl(map[static_cast<int>(x.op) - static_cast<int>(Opc::Shl)], RAX, w);
            g.St(i, RAX);
            break;
        }
        case Opc::UMulHi: g.Ld(RAX, x.a); g.Ld(RCX, x.b); e.Mul(RCX); g.St(i, RDX); break;
        case Opc::SMulHi: g.Ld(RAX, x.a); g.Ld(RCX, x.b); e.ImulRdx(RCX); g.St(i, RDX); break;
        case Opc::UDiv: case Opc::SDiv: {
            // AArch64: x / 0 = 0; INT_MIN / -1 = INT_MIN (x86 would trap), and x / -1 = -x in general
            Label zero, done, minus1;
            g.Ld(RAX, x.a); g.Ld(RCX, x.b);
            e.Test(RCX, RCX, w);
            e.Jcc(Cond::E, zero);
            if (x.op == Opc::SDiv) {
                e.AluRI(Alu::Cmp, RCX, -1, w);
                e.Jcc(Cond::E, minus1);
                if (w) e.Cqo(); else e.Cdq();
                e.Idiv(RCX, w);
            } else {
                e.AluRR(Alu::Xor, RDX, RDX, false);
                e.Div(RCX, w);
            }
            if (!w) e.MovRR(RAX, RAX, false);
            e.Jmp(done);
            if (x.op == Opc::SDiv) { e.Bind(minus1); e.Neg(RAX, w); if (!w) e.MovRR(RAX, RAX, false); e.Jmp(done); }
            e.Bind(zero);
            e.AluRR(Alu::Xor, RAX, RAX, false);
            e.Bind(done);
            g.St(i, RAX);
            break;
        }
        case Opc::SExt8: case Opc::SExt16: case Opc::SExt32:
            g.Ld(RAX, x.a);
            e.Movsx(RAX, RAX, x.op == Opc::SExt8 ? 1 : x.op == Opc::SExt16 ? 2 : 4);
            if (!w) e.MovRR(RAX, RAX, false);
            g.St(i, RAX);
            break;
        case Opc::ZExt8: g.Ld(RAX, x.a); e.Movzx8(RAX, RAX); g.St(i, RAX); break;
        case Opc::ZExt16: g.Ld(RAX, x.a); e.Movzx16(RAX, RAX); g.St(i, RAX); break;
        case Opc::ZExt32: g.Ld(RAX, x.a); e.MovRR(RAX, RAX, false); g.St(i, RAX); break;
        case Opc::AddF: case Opc::SubF:
            g.Ld(RAX, x.a); g.Ld(RCX, x.b);
            e.AluRR(x.op == Opc::AddF ? Alu::Add : Alu::Sub, RAX, RCX, w);
            g.St(i, RAX); // mov does not change the flags
            g.PackFlags(x.op == Opc::AddF, false);
            e.Store(g.Aux(i), RCX, 8);
            break;
        case Opc::AdcF: case Opc::SbcF:
            g.Ld(RAX, x.a); g.Ld(RCX, x.b); g.Ld(RDX, x.c);
            if (x.op == Opc::SbcF) e.AluRI(Alu::Xor, RDX, 1, false); // x86 borrow = NOT carry
            e.Neg(RDX);                                              // CF = (RDX != 0)
            e.AluRR(x.op == Opc::AdcF ? Alu::Adc : Alu::Sbb, RAX, RCX, w);
            g.St(i, RAX);
            g.PackFlags(x.op == Opc::AdcF, false);
            e.Store(g.Aux(i), RCX, 8);
            break;
        case Opc::LogicF:
            g.Ld(RAX, x.a);
            e.Test(RAX, RAX, w);
            g.St(i, RAX);
            g.PackFlags(true, true);
            e.Store(g.Aux(i), RCX, 8);
            break;
        case Opc::Nzcv: e.Load(RAX, g.Aux(x.a), 8); g.St(i, RAX); break;
        case Opc::CondHolds:
            g.Ld(RCX, x.a);
            e.MovRI(RAX, kCondTable[x.aux & 15]);
            e.ShiftCl(Shift::Shr, RAX, false);
            e.AluRI(Alu::And, RAX, 1, false);
            g.St(i, RAX);
            break;
        case Opc::Select:
            g.Ld(RAX, x.b); g.Ld(RCX, x.c); g.Ld(RDX, x.a);
            e.Test(RDX, RDX);
            e.Cmov(Cond::E, RAX, RCX);
            g.St(i, RAX);
            break;
        case Opc::Load: case Opc::Store: case Opc::Interp: {
            if (x.op != Opc::Load) wrote = true;
            if (x.op == Opc::Interp) {
                e.MovRI(RAX, cur_pc);
                e.Store(Mem{R12, kCurPc}, RAX, 8);
                e.MovRI(RAX, x.imm); // by now the host address of the decoded instruction (or 0)
                e.Store(Mem{R12, kCurInst}, RAX, 8);
                e.MovRR(kArg[0], R12);
                g.Call(reinterpret_cast<const void*>(helpers.interp));
                e.Test(RAX, RAX);
                e.Jcc(Cond::NE, interp_stop_at[cur]);
                used_interp[cur] = true;
                break;
            }
            // inline TLB fast path: hit if the page matches and the access stays inside the page
            Label slow, done;
            {
                const unsigned size = 1u << x.aux;
                g.Ld(RCX, x.a);                                   // guest address
                e.MovRR(RDX, RCX);
                e.ShiftI(Shift::Shr, RDX, 12);
                e.AluRI(Alu::And, RDX, kTlbEntries - 1, false);
                e.ShiftI(Shift::Shl, RDX, 4, false);             // 16-byte entries
                e.AluRR(Alu::Add, RDX, R12);
                e.MovRR(R8, RCX);
                e.AluRI(Alu::And, R8, -4096);
                const i32 tlb = x.op == Opc::Load ? kTlbRead : kTlbWrite;
                e.AluRM(Alu::Cmp, R8, Mem{RDX, tlb});
                e.Jcc(Cond::NE, slow);
                e.MovRR(R9, RCX, false);
                e.AluRI(Alu::And, R9, 0xFFF, false);
                e.AluRI(Alu::Cmp, R9, static_cast<i32>(4096 - size), false);
                e.Jcc(Cond::A, slow);                            // crosses into the next page
                e.Load(R8, Mem{RDX, tlb + 8}, 8);
                e.AluRR(Alu::Add, R8, R9);
                if (x.op == Opc::Load) { e.Load(RAX, Mem{R8, 0}, size); g.St(i, RAX); }
                else { g.Ld(RAX, x.b); e.Store(Mem{R8, 0}, RAX, size); }
                e.Jmp(done);
                e.Bind(slow);
            }
            e.MovRI(RAX, cur_pc);
            e.Store(Mem{R12, kCurPc}, RAX, 8);
            e.MovRR(kArg[0], R12);
            g.Ld(kArg[1], x.a);
            if (x.op == Opc::Load) {
                e.MovRI(kArg[2], x.aux);
                g.Call(reinterpret_cast<const void*>(helpers.load));
            } else {
                g.Ld(kArg[2], x.b);
                e.MovRI(kArg[3], x.aux);
                g.Call(reinterpret_cast<const void*>(helpers.store));
            }
            e.Load(RCX, Mem{R12, kStop}, 1);
            e.Test(RCX, RCX, false);
            e.Jcc(Cond::NE, stop_at[cur]);
            used_stop[cur] = true;
            if (x.op == Opc::Load) g.St(i, RAX);
            e.Bind(done);
            break;
        }
        case Opc::Exit:
            e.MovRI(RAX, blk.guest_insts);
            e.Jmp(epilogue);
            break;
        }
    }
    // early exits: a fault stops before instruction k (k retired); an interpreter stop returns n:
    // n - 1 further instructions retired (the interpreted one, if it completed)
    for (u32 k = 0; k <= blk.guest_insts; ++k) {
        if (used_stop[k]) { e.Bind(stop_at[k]); e.MovRI(RAX, k); e.Jmp(epilogue); }
        if (used_interp[k]) { e.Bind(interp_stop_at[k]); e.AluRI(Alu::Add, RAX, static_cast<i32>(k) - 1); e.Jmp(epilogue); }
        if (used_smc[k]) { // k instructions retired; continue at instruction k (retranslated)
            e.Bind(smc_at[k]);
            e.MovRI(RAX, smc_pc[k]);
            e.Store(Mem{RBX, kPcOff}, RAX, 8);
            e.MovRI(RAX, k);
            e.Jmp(epilogue);
        }
    }
    e.Bind(epilogue);
    e.AluRI(Alu::Add, RSP, static_cast<i32>(frame)); // frame <= 64 MiB fits an imm32
    for (Reg r : {R15, R14, R13, R12, RBX, RBP}) e.Pop(r);
    e.Ret();
    for (u32 k = 0; k <= blk.guest_insts; ++k)
        if (!stop_at[k].fixups.empty() || !interp_stop_at[k].fixups.empty() || !smc_at[k].fixups.empty()) return "internal: unbound exit label";
    return "";
}

} // namespace nexus::jit
