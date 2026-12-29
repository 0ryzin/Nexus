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

#include "jit/plan.h"
#include "jit/simd_a64.h"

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
constexpr u32 kLeft = offsetof(JitContext, left), kLeave = offsetof(JitContext, leave), kFast = offsetof(JitContext, fast);
static_assert(sizeof(FastEntry) == 16 && offsetof(FastEntry, code) == 8);
constexpr u32 kTlbRead = offsetof(JitContext, tlb_read), kTlbWrite = offsetof(JitContext, tlb_write);
static_assert(sizeof(TlbEntry) == 16 && offsetof(TlbEntry, offset) == 8 && kTlbWrite == kTlbRead + kTlbEntries * 16 && kTlbEntries * 16 % 4096 == 0 && kTlbEntries * 16 < (1u << 24) && kTlbRead <= 504 && kTlbRead % 8 == 0);
constexpr u32 kVtmp = offsetof(JitContext, vtmp);
static_assert(kVtmp % 16 == 0 && offsetof(State, vreg) % 16 == 0);
// the parts of the State that GetField and SetField reach
struct Field { u32 at; u8 log2; };
constexpr Field kFields[kStateFields] = {{offsetof(State, thumb), 0}, {offsetof(State, itstate), 0}, {offsetof(State, q), 0}, {offsetof(State, ge), 0}, {offsetof(State, fpsr), 2}, {offsetof(State, fpcr), 2}};
static_assert(sizeof(State::itstate) == 1 && sizeof(State::ge) == 1 && sizeof(State::fpsr) == 4 && sizeof(State::fpcr) == 4);
constexpr u32 kTempSave = 8 * kFrameSlots; // where a way to the interpreter keeps X9-X15
constexpr u64 kSpread = 0x08040201; // bits 3..0 <-> the lowest bits of four bytes, by multiplication (no carries)

// Every AArch64 condition can be tested after repeating the operation: the flags are the guest's.
bool CondOk(Opc, unsigned cond) { return cond < 14; }

struct Gen {
    const Block& b;
    const Plan& p;
    Emitter& e;
    std::vector<Reg> loc;   // a value's register
    std::vector<i32> slot;  // or its stack slot
    std::vector<i32> flags; // the slot of a flag-producing operation's packed NZCV, when it is read later
    i64 live_flags = -1;    // the host's flags are those of this operation (nothing else here changes them but NeedFlags)

    bool IsConst(u32 v) const { return b.code[v].op == Opc::Const; }
    u64 K(u32 v) const { return b.code[v].imm; }

    bool Assign() {
        const u32 n = static_cast<u32>(b.code.size());
        loc.assign(n, kNone);
        slot.assign(n, -1);
        flags.assign(n, -1);
        std::vector<Reg> temps, saved;
        for (Reg r = kLastTemp; r >= kFirstTemp; --r) temps.push_back(r);
        for (Reg r = kLastSaved; r >= kFirstSaved; --r) saved.push_back(r);
        std::vector<i32> free_slots;
        i32 slots = 0;
        struct Active { u32 last; Reg reg; i32 slot; };
        std::vector<Active> active;
        for (u32 i = 0; i < n; ++i) {
            for (size_t k = 0; k < active.size();) { // free again once its last reader has read it (that one's result may take it)
                if (active[k].last <= i) {
                    const Active a = active[k];
                    if (a.slot >= 0) free_slots.push_back(a.slot); else (a.reg <= kLastTemp ? temps : saved).push_back(a.reg);
                    active.erase(active.begin() + static_cast<std::ptrdiff_t>(k));
                } else ++k;
            }
            const Inst& x = b.code[i];
            if (x.op == Opc::Nzcv && !p.skip[i] && x.a + 1 != i && flags[x.a] < 0) flags[x.a] = slots++; // (the next instruction reads them directly)
            if (!HasValue(x.op) || p.skip[i] || p.last[i] <= i || x.op == Opc::Const) continue;
            Reg r = kNone;
            if (!p.CrossesCall(i) && !temps.empty()) { r = temps.back(); temps.pop_back(); }
            else if (!saved.empty()) { r = saved.back(); saved.pop_back(); }
            if (r != kNone) loc[i] = r;
            else if (free_slots.empty()) slot[i] = slots++;
            else { slot[i] = free_slots.back(); free_slots.pop_back(); }
            active.push_back({p.last[i], r, slot[i]});
        }
        return slots <= static_cast<i32>(kFrameSlots);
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
    void SlotAccess(bool load, Reg r, i32 s) { if (load) e.Load(r, SP, static_cast<u32>(8 * s), 3); else e.Store(r, SP, static_cast<u32>(8 * s), 3); }

    // The host's flags as the flag-producing operation f leaves them (AddF, SubF, LogicF).
    void NeedFlags(u32 f) {
        if (live_flags == static_cast<i64>(f)) return;
        Operation(f, ZR);
    }
    void Operation(u32 f, Reg d) {
        const Inst& x = b.code[f];
        const bool w = x.ty != Ty::I32;
        const Reg a = Use(x.a, 1);
        if (x.op == Opc::LogicF) e.Logical(Logic::Ands, d, a, a, w);
        else {
            const u64 k = IsConst(x.b) ? K(x.b) & (w ? ~u64{0} : 0xFFFFFFFFu) : 0;
            if (IsConst(x.b) && FitsAdd(k) && a != ZR) e.AddSubImm(x.op == Opc::SubF, true, d, a, static_cast<u32>(k), w);
            else e.AddSub(x.op == Opc::SubF, true, d, a, Use(x.b, 2), w);
        }
        live_flags = f;
    }
    void PackFlags(u32 f) { if (flags[f] >= 0) { e.ReadNzcv(1); e.ShiftI(Shift::Lsr, 1, 1, 28); SlotAccess(false, 1, flags[f]); } }
    // Prepares the host's flags for a condition and returns the condition that says it holds.
    Cond Test(u32 cond_value) {
        const CondSource s = SourceOf(b, p, cond_value);
        if (s.kind == CondSource::Flags) { NeedFlags(s.v); return static_cast<Cond>(s.cond); }
        if (s.kind == CondSource::Packed) {
            const Reg v = Use(s.v, 1);
            e.MovRI(0, kCondTable[s.cond & 15]);
            e.ShiftV(Shift::Lsr, 0, 0, v, false);
            e.LogicalImm(Logic::Ands, ZR, 0, 1, false);
        } else { const Reg v = Use(s.v, 1); e.Logical(Logic::Ands, ZR, v, v, false); }
        live_flags = -1;
        return Cond::NE;
    }
};
} // namespace

void StubA64(Emitter& e, size_t& leave_at) {
    constexpr u32 frame = kTempSave + 64;
    static_assert(frame % 16 == 0 && frame < 4096);
    e.StpPre(29, 30, SP, -96);
    e.Stp(19, 20, SP, 16);
    for (Reg r = kFirstSaved; r <= kLastSaved; r += 2) e.Stp(r, static_cast<Reg>(r + 1), SP, 32 + 8 * (r - kFirstSaved));
    e.AddSubImm(true, false, SP, SP, frame);
    e.MovRR(kState, 0);
    e.MovRR(kCtx, 1);
    e.Br(2);
    leave_at = e.size() * 4;
    e.AddSubImm(false, false, SP, SP, frame);
    for (Reg r = kFirstSaved; r <= kLastSaved; r += 2) e.Ldp(r, static_cast<Reg>(r + 1), SP, 32 + 8 * (r - kFirstSaved));
    e.Ldp(19, 20, SP, 16);
    e.LdpPost(29, 30, SP, 96);
    e.Ret();
}

std::string CompileA64(const Block& blk, const BlockEnv& env, Emitter& e) {
    const Plan plan = MakePlan(blk, CondOk);
    Gen g{blk, plan, e, {}, {}, {}};
    if (!g.Assign()) return "too many values at once";
    const u32 nvals = static_cast<u32>(blk.code.size());

    Label no_budget;
    e.Load(0, kCtx, kLeft, 3);
    e.AddSubImm(true, true, ZR, 0, blk.guest_insts);
    e.Bcond(Cond::CC, no_budget);
    auto retire = [&](u32 n) { if (!n) return; e.Load(0, kCtx, kLeft, 3); e.AddSubImm(true, false, 0, 0, n); e.Store(0, kCtx, kLeft, 3); };
    auto leave = [&] { e.Load(16, kCtx, kLeave, 3); e.Br(16); };
    auto go = [&](u64 pc) { // on to the block at a known PC
        e.MovRI(0, pc);
        e.Store(pc ? 0 : ZR, kState, kPcOff, 3);
        retire(blk.guest_insts);
        e.MovRI(16, reinterpret_cast<u64>(env.link(pc)));
        e.Load(16, 16, 0, 3);
        e.Br(16);
    };

    struct Slow { u32 inst; Label entry, back; u32 cur; u64 pc; };
    Label skip; // the end of the part being passed over
    std::vector<size_t> skip_slow; // the slow paths that go there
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
        if (plan.skip[i]) continue;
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
            if (g.IsConst(x.a)) {
                const u32 k = static_cast<u32>(g.K(x.a)), v = (k >> 3 & 1) | (k >> 2 & 1) << 8 | (k >> 1 & 1) << 16 | (k & 1) << 24;
                if (v) e.MovRI(1, v);
                e.Store(v ? 1 : ZR, kState, kNzcvOff, 2);
                break;
            }
            Reg a = 0;
            if (blk.code[x.a].op == Opc::Nzcv && plan.skip[x.a]) { g.NeedFlags(blk.code[x.a].a); e.ReadNzcv(0); e.ShiftI(Shift::Lsr, 0, 0, 28, false); } else a = g.Use(x.a, 0);
            e.MovRI(1, kSpread);
            e.Mul(1, a, 1, false);
            e.ShiftI(Shift::Lsr, 1, 1, 3, false);
            e.LogicalImm(Logic::And, 1, 1, 0x01010101, false);
            e.Store(1, kState, kNzcvOff, 2);
            break;
        }
        case Opc::Add: case Opc::Sub: {
            const bool sub = x.op == Opc::Sub;
            const Reg d = g.Def(i, 0), a = g.Use(x.a, 1);
            const u64 k = g.IsConst(x.b) ? g.K(x.b) & mask : 0, neg = (0 - k) & mask;
            if (g.IsConst(x.b) && FitsAdd(k) && a != ZR) e.AddSubImm(sub, false, d, a, static_cast<u32>(k), w);
            else if (g.IsConst(x.b) && FitsAdd(neg) && a != ZR) e.AddSubImm(!sub, false, d, a, static_cast<u32>(neg), w);
            else e.AddSub(sub, false, d, a, g.Use(x.b, 2), w);
            g.Done(i, d);
            break;
        }
        case Opc::AddF: case Opc::SubF: case Opc::LogicF: {
            const Reg d = plan.last[i] > i ? g.Def(i, 0) : ZR;
            g.Operation(i, d);
            if (d != ZR) g.Done(i, d);
            g.PackFlags(i);
            break;
        }
        case Opc::AdcF: case Opc::SbcF: {
            const Reg a = g.Use(x.a, 1), m = g.Use(x.b, 2), c = g.Use(x.c, 3), d = g.Def(i, 0);
            e.AddSubImm(true, true, ZR, c == ZR ? (e.MovRR(3, ZR), Reg{3}) : c, 1); // C = (carry in >= 1)
            e.AdcSbc(x.op == Opc::SbcF, true, d, a, m, w);
            g.live_flags = i;
            g.Done(i, d);
            g.PackFlags(i);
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
        case Opc::Clz: { const Reg d = g.Def(i, 0); e.Clz(d, g.Use(x.a, 1), w); g.Done(i, d); break; }
        case Opc::ByteSwap: { const Reg d = g.Def(i, 0); e.Rev(d, g.Use(x.a, 1), w); g.Done(i, d); break; }
        case Opc::GetSpecial: { const Reg d = g.Def(i, 0); e.Load(d, kState, x.aux ? offsetof(State, tpidrro_el0) : offsetof(State, tpidr_el0), 3); g.Done(i, d); break; }
        case Opc::SetExcl:
            e.Store(g.Use(x.a, 0), kState, offsetof(State, excl_addr), 3);
            e.MovRI(1, x.aux);
            e.Store(1, kState, offsetof(State, excl_size), 0);
            e.MovRI(1, 1);
            e.Store(1, kState, offsetof(State, excl_valid), 0);
            e.Store(g.Use(x.b, 0), kState, offsetof(State, excl_value), 3);
            break;
        case Opc::Fence: if (x.aux == kFenceLoads) e.DmbIshLd(); else if (x.aux == kFenceStores) e.DmbIshSt(); else e.DmbIsh(); break;
        case Opc::ClearExcl: e.Store(ZR, kState, offsetof(State, excl_valid), 0); break;
        case Opc::ExclHolds: { // no bit differs in the address or the size, and valid
            const Reg a = g.Use(x.a, 1), d = g.Def(i, 0);
            e.Load(2, kState, offsetof(State, excl_addr), 3);
            e.Logical(Logic::Eor, 2, 2, a);
            e.Load(3, kState, offsetof(State, excl_size), 0);
            e.AddSubImm(true, false, 3, 3, x.aux);
            e.Load(4, kState, offsetof(State, excl_valid), 0);
            e.Logical(Logic::Orr, 2, 2, 3);
            e.AddSubImm(true, true, ZR, 2, 0);
            e.Csel(d, 4, ZR, Cond::EQ);
            g.live_flags = -1;
            g.Done(i, d);
            break;
        }
        case Opc::MoveV: e.LoadQ(0, kCtx, kVtmp + 16 * static_cast<u32>(x.imm - 32)); e.StoreQ(0, kState, VOff(x.aux, 0)); break;
        case Opc::Simd: case Opc::SimdIn: case Opc::SimdOut: {
            const Reg r = x.op == Opc::SimdIn ? g.Use(x.a, 1) : x.op == Opc::SimdOut ? g.Def(i, 0) : Reg{0};
            GenerateSimdA64(x.aux & 2 ? *reinterpret_cast<const SimdForm*>(x.imm) : SimdForm{*reinterpret_cast<const cpu::Inst*>(x.imm)}, e, r, kState, VOff(0, 0));
            if (x.op == Opc::SimdOut) { if (x.aux & 1) g.live_flags = -1; g.Done(i, r); }
            break;
        }
        case Opc::CondHolds: {
            const Reg d = g.Def(i, 0), a = g.Use(x.a, 1);
            e.MovRI(2, kCondTable[x.aux & 15]);
            e.ShiftV(Shift::Lsr, 2, 2, a, false);
            e.LogicalImm(Logic::And, d, 2, 1, false);
            g.Done(i, d);
            break;
        }
        case Opc::Select: {
            const Cond c = g.Test(x.a);
            const Reg t = g.Use(x.b, 2), f = g.Use(x.c, 3), d = g.Def(i, 0);
            e.Csel(d, t, f, c);
            g.Done(i, d);
            break;
        }
        case Opc::GetField: { const Reg d = g.Def(i, 0); e.Load(d, kState, kFields[x.aux].at, kFields[x.aux].log2); g.Done(i, d); break; }
        case Opc::SetField: e.Store(g.Use(x.a, 0), kState, kFields[x.aux].at, kFields[x.aux].log2); break;
        case Opc::GetS: { const Reg d = g.Def(i, 0); e.Load(d, kState, VOff(0, 0) + 4 * x.aux, 2); g.Done(i, d); break; }
        case Opc::SetS: e.Store(g.Use(x.a, 0), kState, VOff(0, 0) + 4 * x.aux, 2); break;
        case Opc::SkipUnless: { const Cond c = g.Test(x.a); e.Bcond(static_cast<Cond>(static_cast<u8>(c) ^ 1), skip); break; }
        case Opc::InterpIf: {
            const Cond c = g.Test(x.a);
            wrote = true;
            slow.push_back({i, {}, {}, cur, cur_pc});
            skip_slow.push_back(slow.size() - 1);
            e.Bcond(c, slow.back().entry);
            break;
        }
        case Opc::SkipEnd:
            e.Bind(skip);
            for (size_t k : skip_slow) e.Bind(slow[k].back);
            skip = {};
            skip_slow.clear();
            g.live_flags = -1;
            break;
        case Opc::Interp:
            wrote = true;
            e.MovRI(0, cur_pc);
            e.Store(0, kCtx, kCurPc, 3);
            e.MovRI(0, x.imm); // the host address of the decoded instruction (or 0)
            e.Store(0, kCtx, kCurInst, 3);
            e.MovRR(0, kCtx);
            e.MovRI(16, reinterpret_cast<u64>(env.helpers.interp));
            e.Blr(16);
            g.live_flags = -1;
            e.Cbz(true, 0, interp_stop_at[cur]);
            break;
        case Opc::Second: break; // (done with its pair)
        case Opc::Load: case Opc::Store: case Opc::StoreExcl: case Opc::LoadPair: case Opc::StorePair: case Opc::LoadV: case Opc::StoreV: {
            // the TLB: a hit if the page of the access's last byte is the one the entry of its first byte holds
            const bool load = x.op == Opc::Load || x.op == Opc::LoadV || x.op == Opc::LoadPair, vector = x.op == Opc::LoadV || x.op == Opc::StoreV;
            const bool pair = x.op == Opc::LoadPair || x.op == Opc::StorePair;
            if (!load) wrote = true;
            slow.push_back({i, {}, {}, cur, cur_pc});
            Slow& s = slow.back();
            const bool excl = x.op == Opc::StoreExcl;
            Label none, again;
            if (excl) { const Reg c = g.Use(x.c, 0); if (c != 0) e.MovRR(0, c); e.Cbz(false, 0, none, false); }
            const u32 size = vector ? 16 : (pair ? 2u : 1u) << x.aux;
            const Reg used = g.Use(x.a, 1), a = used == ZR ? (e.MovRR(1, ZR), Reg{1}) : used;
            if (excl && size > 1) { e.LogicalImm(Logic::And, 2, a, size - 1); e.Cbz(true, 2, s.entry); } // (a fault)
            e.Ubfx(2, a, 12, kTlbBits);
            e.AddSub(false, false, 2, kCtx, 2, true, Shift::Lsl, 4);
            if (!load) e.AddSubImm(false, false, 2, 2, kTlbEntries * 16);
            e.Ldp(3, 4, 2, static_cast<i32>(kTlbRead));
            if (size > 1) { e.AddSubImm(false, false, 5, a, size - 1); e.LogicalImm(Logic::And, 5, 5, ~u64{0xFFF}); } else e.LogicalImm(Logic::And, 5, a, ~u64{0xFFF});
            e.AddSub(true, true, ZR, 5, 3);
            g.live_flags = -1;
            e.Bcond(Cond::NE, s.entry);
            if (vector) {
                const Reg base = x.aux < 32 ? kState : kCtx;
                const u32 off = x.aux < 32 ? VOff(x.aux, 0) : kVtmp + 16 * (x.aux - 32u);
                if (load) { e.LoadQR(0, 4, a); e.StoreQ(0, base, off); } else { e.LoadQ(0, base, off); e.StoreQR(0, 4, a); }
                e.Bind(s.back);
            } else if (pair) {
                e.AddSub(false, false, 5, 4, a);
                if (load) {
                    const Reg d = g.Def(i, 0), d2 = g.Def(i + 1, 1);
                    e.LoadStorePair(true, x.aux, d, d2, 5);
                    e.Bind(s.back);
                    g.Done(i, d);
                    g.Done(i + 1, d2);
                } else {
                    const Reg v = g.Use(x.b, 0);
                    e.LoadStorePair(false, x.aux, v, g.Use(x.c, 2), 5);
                    e.Bind(s.back);
                }
            } else if (excl) {
                e.AddSub(false, false, 5, 4, a);
                const Reg v = g.Use(x.b, 0);
                e.Load(1, kState, offsetof(State, excl_value), 3);
                e.Bind(again);
                e.Ldaxr(2, 5, x.aux);
                e.Logical(Logic::Eor, 2, 2, 1);
                e.MovRI(4, 0);
                Label differs;
                e.Cbz(true, 2, differs);
                e.Stlxr(3, v, 5, x.aux);
                e.Cbz(true, 3, again, false);
                e.MovRI(4, 1);
                e.Bind(differs);
                e.MovRR(0, 4);
                e.Bind(none); // (X0 is 0)
                const Reg d = g.Def(i, 0);
                if (d != 0) e.MovRR(d, 0);
                e.Bind(s.back);
                g.Done(i, d);
            } else if (load) { const Reg d = g.Def(i, 0); e.LoadR(d, 4, a, x.aux); e.Bind(s.back); g.Done(i, d); }
            else { e.StoreR(g.Use(x.b, 0), 4, a, x.aux); e.Bind(s.back); }
            break;
        }
        case Opc::Exit:
            switch (plan.leave) {
            case Plan::Unknown: retire(blk.guest_insts); leave(); break;
            case Plan::Direct: go(plan.target); break;
            case Plan::Either: {
                Label other;
                const Cond c = g.Test(blk.code[plan.exit_select].a);
                e.Bcond(static_cast<Cond>(static_cast<u8>(c) ^ 1), other);
                go(plan.target);
                e.Bind(other);
                go(plan.target_else);
                break;
            }
            case Plan::Indirect: { // (SetPC has stored it)
                retire(blk.guest_insts);
                if (!env.link_computed) { leave(); break; }
                Label miss;
                static_assert(kFastEntries == 4096);
                e.Load(0, kState, kPcOff, 3);
                e.Load(1, kCtx, kFast, 3);
                e.Ubfx(2, 0, env.aarch32 ? 1 : 2, 12);
                if (env.aarch32) {
                    e.Load(3, kState, offsetof(State, thumb), 0);
                    e.ShiftI(Shift::Lsl, 3, 3, 1);
                    e.AddSubImm(false, false, 3, 3, 4u + env.key_low);
                    e.Logical(Logic::Orr, 0, 0, 3, true, false, Shift::Lsl, 60);
                }
                e.AddSub(false, false, 1, 1, 2, true, Shift::Lsl, 4);
                e.Ldp(2, 16, 1, 0);
                e.AddSub(true, true, ZR, 2, 0);
                e.Bcond(Cond::NE, miss);
                e.Br(16);
                e.Bind(miss);
                leave();
                break;
            }
            }
            break;
        }
    }
    for (Slow& s : slow) {
        const Inst& x = blk.code[s.inst];
        e.Bind(s.entry);
        if (x.op == Opc::InterpIf) { // the interpreter runs the instruction; no value may be lost
            for (Reg r = kFirstTemp; r <= kLastTemp; ++r) e.Store(r, SP, kTempSave + 8u * (r - kFirstTemp), 3);
            e.MovRI(0, s.pc);
            e.Store(0, kCtx, kCurPc, 3);
            e.MovRI(0, x.imm);
            e.Store(0, kCtx, kCurInst, 3);
            e.MovRR(0, kCtx);
            e.MovRI(16, reinterpret_cast<u64>(env.helpers.interp));
            e.Blr(16);
            e.Cbz(true, 0, interp_stop_at[s.cur]);
            for (Reg r = kFirstTemp; r <= kLastTemp; ++r) e.Load(r, SP, kTempSave + 8u * (r - kFirstTemp), 3);
            e.B(s.back);
            continue;
        }
        if (x.op == Opc::LoadPair || x.op == Opc::StorePair) { // one after the other
            const bool load = x.op == Opc::LoadPair;
            e.Store(g.Use(x.a, 1), SP, kTempSave + 8, 3);
            if (!load) { e.Store(g.Use(x.b, 2), SP, kTempSave, 3); e.Store(g.Use(x.c, 2), SP, kTempSave + 16, 3); }
            e.MovRI(0, s.pc);
            e.Store(0, kCtx, kCurPc, 3);
            for (u32 k = 0; k < 2; ++k) {
                e.Load(1, SP, kTempSave + 8, 3);
                if (k) e.AddSubImm(false, false, 1, 1, 1u << x.aux);
                if (!load) e.Load(2, SP, kTempSave + 16 * k, 3);
                e.MovRI(load ? 2 : 3, x.aux);
                e.MovRR(0, kCtx);
                e.MovRI(16, load ? reinterpret_cast<u64>(env.helpers.load) : reinterpret_cast<u64>(env.helpers.store));
                e.Blr(16);
                e.Load(1, kCtx, kStop, 0);
                e.Cbz(true, 1, stop_at[s.cur], false);
                if (load && !k) e.Store(0, SP, kTempSave, 3);
            }
            if (load) {
                const Reg d = g.Def(s.inst, 0), d2 = g.Def(s.inst + 1, 1);
                e.MovRR(d2, 0);
                e.Load(d, SP, kTempSave, 3);
            }
            e.B(s.back);
            continue;
        }
        if (const Reg a = g.Use(x.a, 1); a != 1) e.MovRR(1, a); // the address: X1 already, or its register
        const bool load = x.op == Opc::Load || x.op == Opc::LoadV, vector = x.op == Opc::LoadV || x.op == Opc::StoreV;
        if (!load && !vector) if (const Reg v = g.Use(x.b, 2); v != 2) e.MovRR(2, v);
        e.MovRI(0, s.pc);
        e.Store(0, kCtx, kCurPc, 3);
        e.MovRR(0, kCtx);
        if (vector) { if (x.aux < 32) e.AddSubImm(false, false, 2, kState, VOff(x.aux, 0)); else e.AddSubImm(false, false, 2, kCtx, kVtmp + 16 * (x.aux - 32u)); }
        else e.MovRI(load ? 2 : 3, x.aux);
        e.MovRI(16, vector ? (load ? reinterpret_cast<u64>(env.helpers.load_v) : reinterpret_cast<u64>(env.helpers.store_v))
                           : x.op == Opc::StoreExcl ? reinterpret_cast<u64>(env.helpers.store_excl) : load ? reinterpret_cast<u64>(env.helpers.load) : reinterpret_cast<u64>(env.helpers.store));
        e.Blr(16);
        e.Load(1, kCtx, kStop, 0);
        e.Cbz(true, 1, stop_at[s.cur], false);
        if (x.op == Opc::Load || x.op == Opc::StoreExcl) if (const Reg d = g.Def(s.inst, 0); d != 0) e.MovRR(d, 0);
        e.B(s.back);
    }
    // early exits: a fault stops before instruction k (k retired); an interpreter stop returns n:
    // n - 1 further instructions retired (the interpreted one, if it completed)
    for (u32 k = 0; k <= blk.guest_insts; ++k) {
        if (!stop_at[k].fixups.empty()) { e.Bind(stop_at[k]); retire(k); leave(); }
        if (!interp_stop_at[k].fixups.empty()) {
            e.Bind(interp_stop_at[k]);
            e.Load(1, kCtx, kLeft, 3);
            e.AddSub(true, false, 1, 1, 0);
            if (k) e.AddSubImm(true, false, 1, 1, k - 1); else e.AddSubImm(false, false, 1, 1, 1);
            e.Store(1, kCtx, kLeft, 3);
            leave();
        }
        if (!smc_at[k].fixups.empty()) { // k instructions retired; continue at instruction k (retranslated)
            e.Bind(smc_at[k]);
            e.MovRI(0, smc_pc[k]);
            e.Store(0, kState, kPcOff, 3);
            retire(k);
            leave();
        }
    }
    e.Bind(no_budget); // nothing done; the PC is this block's already
    leave();
    return e.ok() ? "" : "a branch out of range";
}

} // namespace nexus::jit
