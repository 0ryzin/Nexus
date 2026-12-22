// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler AArch64 back end (see a64_backend.h).
//
// Registers: X19 = guest State*, X20 = JitContext*. Values live in X9-X15 (not across a helper call) or
// X21-X28 (across one), and in stack slots when those run out. Constants have no register: they become
// immediates, XZR, or are made where they are used. X0-X8, X16 and X17 are scratch; X18 (the platform
// register) is never touched.
//
// The guest's and the host's arithmetic agree here (division by zero, INT_MIN / -1, the carry of a
// subtraction, 32-bit results zero-extended), so most IR operations are one instruction.
#include "jit/a64_backend.h"

#include <cstddef>

namespace nexus::jit {

namespace {
using namespace a64;
using cpu::State;

constexpr Reg kState = 19, kCtx = 20, kNone = 0xFF;
constexpr Reg kFirstSaved = 21, kLastSaved = 28, kFirstTemp = 9, kLastTemp = 15;

constexpr u32 XOff(unsigned r) { return static_cast<u32>(offsetof(State, x) + 8 * r); }
constexpr u32 VOff(unsigned r, u64 half) { return static_cast<u32>(offsetof(State, vreg) + 16 * r + 8 * half); }
constexpr u32 kSpOff = offsetof(State, sp), kPcOff = offsetof(State, pc), kNzcvOff = offsetof(State, n);
static_assert(offsetof(State, z) == kNzcvOff + 1 && offsetof(State, c) == kNzcvOff + 2 && offsetof(State, v) == kNzcvOff + 3 && kNzcvOff % 4 == 0 && sizeof(bool) == 1);
constexpr u32 kCurPc = offsetof(JitContext, cur_pc), kCurInst = offsetof(JitContext, cur_inst), kStop = offsetof(JitContext, stop), kCodeWritten = offsetof(JitContext, code_written);
constexpr u32 kTlbRead = offsetof(JitContext, tlb_read), kTlbWrite = offsetof(JitContext, tlb_write);
static_assert(sizeof(TlbEntry) == 16 && offsetof(TlbEntry, host) == 8 && kTlbEntries == 256 && kTlbWrite == kTlbRead + 4096 && kTlbRead <= 504 && kTlbRead % 8 == 0);
constexpr u64 kSpread = 0x08040201; // bits 3..0 <-> the lowest bits of four bytes, by multiplication (no carries)

struct Gen {
    const Block& b;
    Emitter& e;
    std::vector<Reg> loc;   // a value's register
    std::vector<i32> slot;  // or its stack slot
    std::vector<i32> flags; // the slot of a flag-producing instruction's NZCV, when it is read later
    u32 slots = 0;
    u32 saved_used = 0;     // callee-saved value registers in use

    bool IsConst(u32 v) const { return b.code[v].op == Opc::Const; }
    u64 K(u32 v) const { return b.code[v].imm; }
    static u32 SlotOff(i32 s) { return static_cast<u32>(8 * s); }

    void Assign() {
        const u32 n = static_cast<u32>(b.code.size());
        loc.assign(n, kNone);
        slot.assign(n, -1);
        flags.assign(n, -1);
        std::vector<u32> last(n, 0), calls_before(n + 1, 0);
        for (u32 i = 0; i < n; ++i) {
            const Inst& x = b.code[i];
            const u32 ops[3] = {x.a, x.b, x.c};
            for (int k = 0; k < NumOperands(x.op); ++k) last[ops[k]] = i;
            calls_before[i + 1] = calls_before[i] + (x.op == Opc::Load || x.op == Opc::Store || x.op == Opc::Interp);
            if (x.op == Opc::Nzcv && x.a + 1 != i && flags[x.a] < 0) flags[x.a] = static_cast<i32>(slots++); // (the next instruction reads them directly)
        }
        std::vector<std::pair<u32, Reg>> active;
        std::vector<Reg> temps, saved;
        for (Reg r = kLastTemp; r >= kFirstTemp; --r) temps.push_back(r);
        for (Reg r = kLastSaved; r >= kFirstSaved; --r) saved.push_back(r);
        for (u32 i = 0; i < n; ++i) {
            // a register is free again once its value's last user has read it, so that user's result may take it
            for (size_t k = 0; k < active.size();) {
                if (active[k].first <= i) {
                    const Reg r = active[k].second;
                    (r <= kLastTemp ? temps : saved).push_back(r);
                    active.erase(active.begin() + static_cast<std::ptrdiff_t>(k));
                } else ++k;
            }
            const Inst& x = b.code[i];
            if (!HasValue(x.op) || last[i] <= i || x.op == Opc::Const) continue;
            const bool call = calls_before[last[i]] != calls_before[i + 1]; // one runs strictly between
            Reg r = kNone;
            if (!call && !temps.empty()) { r = temps.back(); temps.pop_back(); }
            else if (!saved.empty()) { r = saved.back(); saved.pop_back(); saved_used |= 1u << r; }
            if (r == kNone) { slot[i] = static_cast<i32>(slots++); continue; }
            loc[i] = r;
            active.push_back({last[i], r});
        }
    }
    // The register that holds v: its own, XZR for zero, or `tmp`, loaded.
    Reg Use(u32 v, Reg tmp) {
        if (IsConst(v)) { if (!K(v)) return ZR; e.MovRI(tmp, K(v)); return tmp; }
        if (loc[v] != kNone) return loc[v];
        SlotAccess(true, tmp, slot[v]);
        return tmp;
    }
    // Where to compute i, and storing it when that was only scratch.
    Reg Def(u32 i, Reg tmp) const { return loc[i] != kNone ? loc[i] : tmp; }
    void Done(u32 i, Reg r) { if (loc[i] == kNone && slot[i] >= 0) SlotAccess(false, r, slot[i]); }
    void SlotAccess(bool load, Reg r, i32 s) {
        const u32 off = SlotOff(s);
        if (off < 32768) { if (load) e.Load(r, SP, off, 3); else e.Store(r, SP, off, 3); return; }
        e.MovRI(17, off); // ([SP, X17])
        if (load) e.LoadR(r, SP, 17, 3); else e.StoreR(r, SP, 17, 3);
    }
};
} // namespace

std::string CompileA64(const Block& blk, const Helpers& helpers, Emitter& e) {
    Gen g{blk, e, {}, {}, {}};
    g.Assign();
    const u32 nvals = static_cast<u32>(blk.code.size());
    const u32 frame = (g.slots * 8 + 15) & ~15u;
    if (frame > 1u << 20) return "block too large";

    // prologue: X29/X30, X19/X20 and the pairs of value registers that are used
    e.StpPre(29, 30, SP, -96);
    e.Stp(19, 20, SP, 16);
    auto pairs = [&](bool load) {
        for (Reg r = kFirstSaved; r <= kLastSaved; r += 2)
            if (g.saved_used >> r & 3) { const i32 at = 32 + 8 * (r - kFirstSaved); if (load) e.Ldp(r, static_cast<Reg>(r + 1), SP, at); else e.Stp(r, static_cast<Reg>(r + 1), SP, at); }
    };
    pairs(false);
    for (u32 left = frame; left;) { // a page at a time, so that the stack's guard page is met
        const u32 n = left > 4096 ? 4096 : left;
        e.AddSubImm(true, false, SP, SP, n);
        if (left > 4096) e.Store(ZR, SP, 0, 3);
        left -= n;
    }
    e.MovRR(kState, 0);
    e.MovRR(kCtx, 1);

    Label epilogue;
    struct Slow { u32 inst; Label entry, back; u32 cur; u64 pc; };
    std::vector<Slow> slow; // the helper calls of loads and stores, after the block's own code
    slow.reserve(nvals);
    std::vector<Label> stop_at(blk.guest_insts + 1), interp_stop_at(blk.guest_insts + 1), smc_at(blk.guest_insts + 1);
    std::vector<u64> smc_pc(blk.guest_insts + 1, 0);
    u32 cur = 0;
    u64 cur_pc = blk.pc;
    bool wrote = false; // the current guest instruction stores (natively or through the interpreter)

    for (u32 i = 0; i < nvals; ++i) {
        const Inst& x = blk.code[i];
        const bool w = x.ty != Ty::I32;
        const u64 mask = w ? ~u64{0} : 0xFFFFFFFFu;
        switch (x.op) {
        case Opc::GuestInst:
            if (wrote) { // self-modifying code: if the previous instruction wrote translated code, leave here
                e.Load(0, kCtx, kCodeWritten, 0);
                e.Cbz(true, 0, smc_at[x.aux], false);
                smc_pc[x.aux] = x.imm;
                wrote = false;
            }
            cur = x.aux; cur_pc = x.imm;
            break;
        case Opc::Const: break; // made where it is used
        case Opc::GetX: case Opc::GetSP: case Opc::GetV: {
            const Reg d = g.Def(i, 0);
            e.Load(d, kState, x.op == Opc::GetX ? XOff(x.aux) : x.op == Opc::GetSP ? kSpOff : VOff(x.aux, x.imm), 3);
            g.Done(i, d);
            break;
        }
        case Opc::SetX: e.Store(g.Use(x.a, 0), kState, XOff(x.aux), 3); break;
        case Opc::SetSP: e.Store(g.Use(x.a, 0), kState, kSpOff, 3); break;
        case Opc::SetPC: e.Store(g.Use(x.a, 0), kState, kPcOff, 3); break;
        case Opc::SetV: e.Store(g.Use(x.a, 0), kState, VOff(x.aux, x.imm), 3); break;
        case Opc::GetNZCV: { // the bytes n, z, c, v (0 or 1) to bits 3..0
            const Reg d = g.Def(i, 0);
            e.Load(0, kState, kNzcvOff, 2);
            e.MovRI(1, kSpread);
            e.Mul(0, 0, 1, false);
            e.Ubfx(d, 0, 24, 4, false);
            g.Done(i, d);
            break;
        }
        case Opc::SetNZCV: {
            const Reg a = g.Use(x.a, 0);
            e.MovRI(1, kSpread);
            e.Mul(1, a, 1, false);
            e.ShiftI(Shift::Lsr, 1, 1, 3, false);
            e.LogicalImm(Logic::And, 1, 1, 0x01010101, false);
            e.Store(1, kState, kNzcvOff, 2);
            break;
        }
        case Opc::Add: case Opc::Sub: case Opc::AddF: case Opc::SubF: {
            const bool sub = x.op == Opc::Sub || x.op == Opc::SubF, f = x.op == Opc::AddF || x.op == Opc::SubF;
            const Reg d = g.Def(i, 0), a = g.Use(x.a, 1);
            const u64 k = g.IsConst(x.b) ? g.K(x.b) & mask : 0, neg = (0 - k) & mask;
            if (g.IsConst(x.b) && FitsAdd(k) && a != ZR) e.AddSubImm(sub, f, d, a, static_cast<u32>(k), w);
            else if (g.IsConst(x.b) && !f && FitsAdd(neg) && a != ZR) e.AddSubImm(!sub, false, d, a, static_cast<u32>(neg), w);
            else e.AddSub(sub, f, d, a, g.Use(x.b, 2), w);
            g.Done(i, d); // (stores and loads leave the flags alone)
            if (f && g.flags[i] >= 0) { e.ReadNzcv(1); e.ShiftI(Shift::Lsr, 1, 1, 28); g.SlotAccess(false, 1, g.flags[i]); }
            break;
        }
        case Opc::AdcF: case Opc::SbcF: {
            const Reg a = g.Use(x.a, 1), m = g.Use(x.b, 2), c = g.Use(x.c, 3), d = g.Def(i, 0);
            e.AddSubImm(true, true, ZR, c == ZR ? (e.MovRR(3, ZR), Reg{3}) : c, 1); // C = (carry in >= 1)
            e.AdcSbc(x.op == Opc::SbcF, true, d, a, m, w);
            g.Done(i, d);
            if (g.flags[i] >= 0) { e.ReadNzcv(1); e.ShiftI(Shift::Lsr, 1, 1, 28); g.SlotAccess(false, 1, g.flags[i]); }
            break;
        }
        case Opc::LogicF: {
            const Reg a = g.Use(x.a, 1), d = g.Def(i, 0);
            e.Logical(Logic::Ands, d, a, a, w);
            g.Done(i, d);
            if (g.flags[i] >= 0) { e.ReadNzcv(1); e.ShiftI(Shift::Lsr, 1, 1, 28); g.SlotAccess(false, 1, g.flags[i]); }
            break;
        }
        case Opc::Nzcv: {
            const Reg d = g.Def(i, 0);
            if (x.a + 1 == i) { e.ReadNzcv(d); e.ShiftI(Shift::Lsr, d, d, 28); } // the host's flags are still that operation's
            else g.SlotAccess(true, d, g.flags[x.a]);
            g.Done(i, d);
            break;
        }
        case Opc::And: case Opc::Or: case Opc::Xor: {
            const Logic op = x.op == Opc::And ? Logic::And : x.op == Opc::Or ? Logic::Orr : Logic::Eor;
            const Reg d = g.Def(i, 0), a = g.Use(x.a, 1);
            if (!(g.IsConst(x.b) && e.LogicalImm(op, d, a, g.K(x.b) & mask, w))) e.Logical(op, d, a, g.Use(x.b, 2), w);
            g.Done(i, d);
            break;
        }
        case Opc::AndNot: { const Reg d = g.Def(i, 0), a = g.Use(x.a, 1); e.Logical(Logic::And, d, a, g.Use(x.b, 2), w, true); g.Done(i, d); break; }
        case Opc::Not: { const Reg d = g.Def(i, 0); e.Logical(Logic::Orr, d, ZR, g.Use(x.a, 1), w, true); g.Done(i, d); break; }
        case Opc::Neg: { const Reg d = g.Def(i, 0); e.AddSub(true, false, d, ZR, g.Use(x.a, 1), w); g.Done(i, d); break; }
        case Opc::Mul: { const Reg d = g.Def(i, 0), a = g.Use(x.a, 1); e.Mul(d, a, g.Use(x.b, 2), w); g.Done(i, d); break; }
        case Opc::UMulHi: case Opc::SMulHi: { const Reg d = g.Def(i, 0), a = g.Use(x.a, 1); e.Mulh(x.op == Opc::SMulHi, d, a, g.Use(x.b, 2)); g.Done(i, d); break; }
        case Opc::UDiv: case Opc::SDiv: { const Reg d = g.Def(i, 0), a = g.Use(x.a, 1); e.Div(x.op == Opc::SDiv, d, a, g.Use(x.b, 2), w); g.Done(i, d); break; }
        case Opc::Shl: case Opc::Lshr: case Opc::Ashr: case Opc::Ror: {
            const Shift op = static_cast<Shift>(static_cast<int>(x.op) - static_cast<int>(Opc::Shl));
            const Reg d = g.Def(i, 0), a = g.Use(x.a, 1);
            if (g.IsConst(x.b)) e.ShiftI(op, d, a, static_cast<unsigned>(g.K(x.b)) & (w ? 63 : 31), w); else e.ShiftV(op, d, a, g.Use(x.b, 2), w);
            g.Done(i, d);
            break;
        }
        case Opc::SExt8: case Opc::SExt16: case Opc::SExt32: { const Reg d = g.Def(i, 0); e.Sbfx(d, g.Use(x.a, 1), 0, x.op == Opc::SExt8 ? 8 : x.op == Opc::SExt16 ? 16 : 32, w); g.Done(i, d); break; }
        case Opc::ZExt8: case Opc::ZExt16: { const Reg d = g.Def(i, 0); e.Ubfx(d, g.Use(x.a, 1), 0, x.op == Opc::ZExt8 ? 8 : 16, false); g.Done(i, d); break; }
        case Opc::ZExt32: { const Reg d = g.Def(i, 0); e.MovRR(d, g.Use(x.a, 1), false); g.Done(i, d); break; }
        case Opc::CondHolds: {
            const Reg d = g.Def(i, 0), a = g.Use(x.a, 1);
            e.MovRI(2, kCondTable[x.aux & 15]);
            e.ShiftV(Shift::Lsr, 2, 2, a, false);
            e.LogicalImm(Logic::And, d, 2, 1, false);
            g.Done(i, d);
            break;
        }
        case Opc::Select: {
            const Reg c = g.Use(x.a, 1), t = g.Use(x.b, 2), f = g.Use(x.c, 3), d = g.Def(i, 0);
            e.Logical(Logic::Ands, ZR, c, c);
            e.Csel(d, t, f, Cond::NE);
            g.Done(i, d);
            break;
        }
        case Opc::Interp:
            wrote = true;
            e.MovRI(0, cur_pc);
            e.Store(0, kCtx, kCurPc, 3);
            e.MovRI(0, x.imm); // the host address of the decoded instruction (or 0)
            e.Store(0, kCtx, kCurInst, 3);
            e.MovRR(0, kCtx);
            e.MovRI(16, reinterpret_cast<u64>(helpers.interp));
            e.Blr(16);
            e.Cbz(true, 0, interp_stop_at[cur]);
            break;
        case Opc::Load: case Opc::Store: {
            // the TLB: a hit if the page of the access's last byte is the one the entry of its first byte holds
            if (x.op == Opc::Store) wrote = true;
            slow.push_back({i, {}, {}, cur, cur_pc});
            Slow& s = slow.back();
            const u32 size = 1u << x.aux;
            const Reg a = g.Use(x.a, 1) == ZR ? (e.MovRR(1, ZR), Reg{1}) : g.IsConst(x.a) || g.loc[x.a] == kNone ? Reg{1} : g.loc[x.a];
            e.Ubfx(2, a, 12, 8);
            e.AddSub(false, false, 2, kCtx, 2, true, Shift::Lsl, 4);
            if (x.op == Opc::Store) e.AddSubImm(false, false, 2, 2, 4096);
            e.Ldp(3, 4, 2, static_cast<i32>(kTlbRead));
            if (size > 1) { e.AddSubImm(false, false, 5, a, size - 1); e.LogicalImm(Logic::And, 5, 5, ~u64{0xFFF}); } else e.LogicalImm(Logic::And, 5, a, ~u64{0xFFF});
            e.AddSub(true, true, ZR, 5, 3);
            e.Bcond(Cond::NE, s.entry);
            e.LogicalImm(Logic::And, 5, a, 0xFFF);
            if (x.op == Opc::Load) { const Reg d = g.Def(i, 0); e.LoadR(d, 4, 5, x.aux); e.Bind(s.back); g.Done(i, d); }
            else { e.StoreR(g.Use(x.b, 0), 4, 5, x.aux); e.Bind(s.back); }
            break;
        }
        case Opc::Exit:
            e.MovRI(0, blk.guest_insts);
            e.B(epilogue);
            break;
        }
    }
    for (Slow& s : slow) {
        const Inst& x = blk.code[s.inst];
        e.Bind(s.entry);
        if (const Reg a = g.Use(x.a, 1); a != 1) e.MovRR(1, a); // the address: X1 already, or its register
        if (x.op == Opc::Store) if (const Reg v = g.Use(x.b, 2); v != 2) e.MovRR(2, v);
        e.MovRI(0, s.pc);
        e.Store(0, kCtx, kCurPc, 3);
        e.MovRR(0, kCtx);
        e.MovRI(x.op == Opc::Load ? 2 : 3, x.aux);
        e.MovRI(16, x.op == Opc::Load ? reinterpret_cast<u64>(helpers.load) : reinterpret_cast<u64>(helpers.store));
        e.Blr(16);
        e.Load(1, kCtx, kStop, 0);
        e.Cbz(true, 1, stop_at[s.cur], false);
        if (x.op == Opc::Load) if (const Reg d = g.Def(s.inst, 0); d != 0) e.MovRR(d, 0);
        e.B(s.back);
    }
    // early exits: a fault stops before instruction k (k retired); an interpreter stop returns n:
    // n - 1 further instructions retired (the interpreted one, if it completed)
    for (u32 k = 0; k <= blk.guest_insts; ++k) {
        if (!stop_at[k].fixups.empty()) { e.Bind(stop_at[k]); e.MovRI(0, k); e.B(epilogue); }
        if (!interp_stop_at[k].fixups.empty()) {
            e.Bind(interp_stop_at[k]);
            if (k) e.AddSubImm(false, false, 0, 0, k - 1); else e.AddSubImm(true, false, 0, 0, 1);
            e.B(epilogue);
        }
        if (!smc_at[k].fixups.empty()) { // k instructions retired; continue at instruction k (retranslated)
            e.Bind(smc_at[k]);
            e.MovRI(0, smc_pc[k]);
            e.Store(0, kState, kPcOff, 3);
            e.MovRI(0, k);
            e.B(epilogue);
        }
    }
    e.Bind(epilogue);
    for (u32 left = frame; left;) { const u32 n = left >= 4096 ? left & ~4095u : left; e.AddSubImm(false, false, SP, SP, n); left -= n; }
    pairs(true);
    e.Ldp(19, 20, SP, 16);
    e.LdpPost(29, 30, SP, 96);
    e.Ret();
    return e.ok() ? "" : "a branch out of range";
}

} // namespace nexus::jit
