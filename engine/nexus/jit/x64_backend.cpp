// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler x86-64 back end (see x64_backend.h).
//
// Registers: RBX = guest State*, R12 = JitContext*. RAX, RCX and RDX are scratch. Values live in the other
// registers: those a call may change (R8-R11, and RSI and RDI on System V) when no helper call happens in
// between, and RBP and R13-R15 (RSI and RDI too on Windows) across one; then in stack slots. Constants have no
// register: they become immediates or are made where they are used. The stack has the shadow area that Windows
// x64 calls require at its bottom, then the slots.
#include "jit/x64_backend.h"

#include <algorithm>
#include <cstddef>

#include "jit/plan.h"
#include "jit/simd_x64.h"

namespace nexus::jit {

namespace {
using namespace x64;
using cpu::State;

constexpr Reg kNoReg = static_cast<Reg>(0xFF);
#if defined(_WIN32)
constexpr Reg kArg[4] = {RCX, RDX, R8, R9};
constexpr Reg kSaved[] = {RBP, R13, R14, R15, RSI, RDI};
constexpr Reg kTemps[] = {R8, R9, R10, R11};
#else
constexpr Reg kArg[4] = {RDI, RSI, RDX, RCX};
constexpr Reg kSaved[] = {RBP, R13, R14, R15};
constexpr Reg kTemps[] = {R8, R9, R10, R11, RSI, RDI};
#endif
constexpr i32 kShadow = 32;
constexpr i32 kTempSave = kShadow + 8 * static_cast<i32>(kFrameSlots); // where a SIMD instruction's way to the interpreter keeps kTemps

i32 XOff(unsigned r) { return static_cast<i32>(offsetof(State, x) + 8 * r); }
i32 VOff(unsigned r, u64 half) { return static_cast<i32>(offsetof(State, vreg) + 16 * r + 8 * half); }
constexpr i32 kSpOff = offsetof(State, sp), kPcOff = offsetof(State, pc), kNzcvOff = offsetof(State, n);
static_assert(offsetof(State, z) == kNzcvOff + 1 && offsetof(State, c) == kNzcvOff + 2 && offsetof(State, v) == kNzcvOff + 3 && sizeof(bool) == 1);
constexpr i32 kCurPc = offsetof(JitContext, cur_pc), kStop = offsetof(JitContext, stop), kCurInst = offsetof(JitContext, cur_inst), kCodeWritten = offsetof(JitContext, code_written);
constexpr i32 kLeft = offsetof(JitContext, left), kLeave = offsetof(JitContext, leave), kFast = offsetof(JitContext, fast);
constexpr i32 kTlbRead = offsetof(JitContext, tlb_read), kTlbWrite = offsetof(JitContext, tlb_write);
static_assert(sizeof(TlbEntry) == 16 && offsetof(TlbEntry, offset) == 8 && sizeof(FastEntry) == 16 && offsetof(FastEntry, code) == 8);
constexpr i32 kVtmp = offsetof(JitContext, vtmp), kConsts = offsetof(JitContext, consts);
static_assert(sizeof(JitContext::consts) == sizeof(u64) * 2 * kSimdConsts);
// the parts of the State that GetField and SetField reach
struct Field { i32 at; u8 log2; };
constexpr Field kFields[kStateFields] = {{offsetof(State, thumb), 0}, {offsetof(State, itstate), 0}, {offsetof(State, q), 0}, {offsetof(State, ge), 0}, {offsetof(State, fpsr), 2}, {offsetof(State, fpcr), 2}};
static_assert(sizeof(State::itstate) == 1 && sizeof(State::ge) == 1 && sizeof(State::fpsr) == 4 && sizeof(State::fpcr) == 4);
constexpr i32 kSpread = 0x08040201; // bits 3..0 <-> the lowest bits of four bytes, by multiplication (no carries)

// The x86 condition for an AArch64 one after repeating `op` (x86's carry after a subtraction is the borrow).
// False when one x86 condition cannot say it.
bool HostCond(Opc op, unsigned cond, Cond& out) {
    static const Cond sub[14] = {Cond::E, Cond::NE, Cond::AE, Cond::B, Cond::S, Cond::NS, Cond::O, Cond::NO, Cond::A, Cond::BE, Cond::GE, Cond::L, Cond::G, Cond::LE};
    if (cond >= 14) return false;
    out = sub[cond];
    if (op == Opc::SubF) return true;
    if (cond == 8 || cond == 9) return false;                 // HI, LS: carry and not zero
    if (cond == 2 || cond == 3) { out = cond == 2 ? Cond::B : Cond::AE; return op == Opc::AddF; } // CS, CC (LogicF: constant)
    return true;
}
bool CondOk(Opc op, unsigned cond) { Cond c; return HostCond(op, cond, c); }
Cond Not(Cond c) { return static_cast<Cond>(static_cast<u8>(c) ^ 1); }
bool Imm32(u64 v) { return static_cast<i64>(v) == static_cast<i32>(v); }

struct Gen {
    const Block& b;
    const Plan& p;
    Emitter& e;
    std::vector<Reg> loc;
    std::vector<i32> slot;
    std::vector<i32> flags; // the slot of an operation's packed NZCV, when it is read later
    i64 live_flags = -1;    // the host's flags are those of this operation, while nothing was generated since `flags_at`
    size_t flags_at = 0;
    bool ok = true;

    bool Assign() {
        const u32 n = static_cast<u32>(b.code.size());
        loc.assign(n, kNoReg);
        slot.assign(n, -1);
        flags.assign(n, -1);
        std::vector<Reg> temps(std::rbegin(kTemps), std::rend(kTemps)), saved(std::rbegin(kSaved), std::rend(kSaved));
        std::vector<i32> free_slots;
        i32 slots = 0;
        auto new_slot = [&] { if (free_slots.empty()) return slots++; const i32 s = free_slots.back(); free_slots.pop_back(); return s; };
        struct Active { u32 last; Reg reg; i32 slot; };
        std::vector<Active> active;
        for (u32 i = 0; i < n; ++i) {
            for (size_t k = 0; k < active.size();) { // free again once its last reader has read it (that one's result may take it)
                if (active[k].last <= i) {
                    const Active a = active[k];
                    if (a.slot >= 0) free_slots.push_back(a.slot);
                    else (std::find(std::begin(kTemps), std::end(kTemps), a.reg) != std::end(kTemps) ? temps : saved).push_back(a.reg);
                    active.erase(active.begin() + static_cast<std::ptrdiff_t>(k));
                } else ++k;
            }
            const Inst& x = b.code[i];
            if (x.op == Opc::Nzcv && !p.skip[i] && flags[x.a] < 0) flags[x.a] = slots++; // (packed when the operation runs)
            if (!HasValue(x.op) || p.skip[i] || p.last[i] <= i || x.op == Opc::Const) continue;
            Reg r = kNoReg;
            if (!p.CrossesCall(i) && !temps.empty()) { r = temps.back(); temps.pop_back(); }
            else if (!saved.empty()) { r = saved.back(); saved.pop_back(); }
            if (r == kNoReg) slot[i] = new_slot(); else loc[i] = r;
            active.push_back({p.last[i], r, slot[i]});
        }
        return slots <= static_cast<i32>(kFrameSlots);
    }
    static Mem Slot(i32 s) { return Mem{RSP, kShadow + 8 * s}; }
    bool IsConst(u32 v) const { return b.code[v].op == Opc::Const; }
    u64 K(u32 v) const { return b.code[v].imm; }
    void Ld(Reg r, u32 v) { // the value in r
        if (IsConst(v)) e.MovRI(r, K(v));
        else if (loc[v] != kNoReg) { if (loc[v] != r) e.MovRR(r, loc[v]); }
        else e.Load(r, Slot(slot[v]), 8);
    }
    Reg Use(u32 v, Reg tmp) { // a register that holds the value: its own, or tmp
        if (!IsConst(v) && loc[v] != kNoReg) return loc[v];
        Ld(tmp, v);
        return tmp;
    }
    Reg Def(u32 i, Reg tmp) const { return loc[i] != kNoReg ? loc[i] : tmp; }
    void Done(u32 i, Reg r) { if (loc[i] == kNoReg && slot[i] >= 0) e.Store(Slot(slot[i]), r, 8); }

    // d = a op v, for d free to change (d may be v's register if the operation commutes, or it is not)
    void Binary(Alu op, Reg d, u32 a, u32 v, bool w) {
        const u64 mask = w ? ~u64{0} : 0xFFFFFFFFu;
        if (IsConst(v) && (!w || Imm32(K(v)))) { Mov(d, a, w); e.AluRI(op, d, static_cast<i32>(K(v) & mask), w); return; }
        const bool commutes = op == Alu::Add || op == Alu::And || op == Alu::Or || op == Alu::Xor;
        if (!IsConst(v) && loc[v] == d && !(IsConst(a) ? false : loc[a] == d)) {
            if (commutes) { e.AluRR(op, d, Use(a, RAX), w); return; }
            e.MovRR(RCX, d);
            Mov(d, a, w);
            e.AluRR(op, d, RCX, w);
            return;
        }
        const Reg r = Use(v, RCX);
        Mov(d, a, w);
        e.AluRR(op, d, r, w);
    }
    void Mov(Reg d, u32 a, bool w) { if (IsConst(a)) e.MovRI(d, K(a)); else if (loc[a] == kNoReg) e.Load(d, Slot(slot[a]), 8); else if (loc[a] != d) e.MovRR(d, loc[a], w); }

    void FlagsOf(u32 f) { live_flags = f; flags_at = e.size(); }
    // The host's flags as the flag-producing operation f leaves them (AddF, SubF, LogicF).
    void NeedFlags(u32 f) {
        if (live_flags == static_cast<i64>(f) && flags_at == e.size()) return;
        const Inst& x = b.code[f];
        const bool w = x.ty != Ty::I32;
        const u64 mask = w ? ~u64{0} : 0xFFFFFFFFu;
        if (x.op == Opc::LogicF) { const Reg a = Use(x.a, RAX); e.Test(a, a, w); }
        else if (x.op == Opc::SubF) {
            const Reg a = Use(x.a, RAX);
            if (IsConst(x.b) && (!w || Imm32(K(x.b)))) { if (K(x.b) & mask) e.AluRI(Alu::Cmp, a, static_cast<i32>(K(x.b) & mask), w); else e.Test(a, a, w); } // (minus 0: no borrow, no overflow)
            else e.AluRR(Alu::Cmp, a, Use(x.b, RCX), w);
        } else { Ld(RAX, x.a); if (IsConst(x.b) && (!w || Imm32(K(x.b)))) e.AluRI(Alu::Add, RAX, static_cast<i32>(K(x.b) & mask), w); else e.AluRR(Alu::Add, RAX, Use(x.b, RCX), w); }
        FlagsOf(f);
    }
    // The flags of the operation just generated, packed, into its slot.
    void PackFlags(u32 f) {
        const Inst& x = b.code[f];
        const bool carry = x.op == Opc::AddF || x.op == Opc::AdcF, logic = x.op == Opc::LogicF;
        e.Setcc(Cond::S, RAX);
        e.Setcc(Cond::E, RCX);
        e.Setcc(Cond::O, RDX);
        if (!logic) { // (MOV and LEA keep the flags; SETcc needs the byte registers)
            const Mem at = Slot(flags[f]);
            e.SetccM(carry ? Cond::B : Cond::AE, at);
            e.Movzx8(RAX, RAX); e.Movzx8(RCX, RCX); e.Movzx8(RDX, RDX);
            e.Lea(RAX, Mem{RCX, 0, RAX, 1});            // n:z
            e.Load(RCX, at, 1);
            e.Lea(RAX, Mem{RCX, 0, RAX, 1});            // n:z:c
            e.Lea(RAX, Mem{RDX, 0, RAX, 1});            // n:z:c:v
        } else {
            e.Movzx8(RAX, RAX); e.Movzx8(RCX, RCX);
            e.Lea(RAX, Mem{RCX, 0, RAX, 1});
            e.ShiftI(Shift::Shl, RAX, 2, false);
        }
        e.Store(Slot(flags[f]), RAX, 8);
    }
    // Prepares the host's flags for a condition and returns the host condition that says it holds.
    Cond Test(u32 cond_value) {
        const CondSource s = SourceOf(b, p, cond_value);
        if (s.kind == CondSource::Flags) { NeedFlags(s.v); Cond c = Cond::E; ok &= HostCond(b.code[s.v].op, s.cond, c); return c; }
        if (s.kind == CondSource::Packed) { const Reg v = Use(s.v, RCX); e.MovRI(RAX, kCondTable[s.cond & 15]); e.Bt(RAX, v, false); return Cond::B; }
        const Reg v = Use(s.v, RCX);
        e.Test(v, v, false);
        return Cond::NE;
    }
    void Call(unsigned thunk, u64 pc) { e.MovRI(RAX, pc); e.CallM(Mem{R12, static_cast<i32>(offsetof(JitContext, thunks) + 8 * thunk)}); }
    void StorePc(u64 pc) { if (Imm32(pc)) e.StoreImm32(Mem{RBX, kPcOff}, static_cast<i32>(pc), 8); else { e.MovRI(RAX, pc); e.Store(Mem{RBX, kPcOff}, RAX, 8); } }
};
} // namespace

// The code around a helper's call, which generated code calls with the guest's PC in RAX, the address in the helper's second argument
// and a value (or where one is) in its third; the interpreter's instruction is in RCX. The flags say afterwards whether to stop (not
// zero). kThunkInterpKeep keeps the registers that a call may change.
static void ThunksX64(Emitter& e, const Helpers& h, size_t (&at)[kThunks]) {
    constexpr i32 room = kShadow + 8; // (with the return address: aligned)
    const auto call = [&](const void* fn) {
        e.MovRR(kArg[0], R12);
        e.MovRI(RAX, reinterpret_cast<u64>(fn));
        e.AluRI(Alu::Sub, RSP, room);
        e.CallR(RAX);
        e.AluRI(Alu::Add, RSP, room);
    };
    const auto access = [&](unsigned which, const void* fn, int size_in, unsigned size) {
        at[which] = e.size();
        e.Store(Mem{R12, kCurPc}, RAX, 8);
        if (size_in >= 0) e.MovRI(kArg[size_in], size);
        call(fn);
        e.Load(RCX, Mem{R12, kStop}, 1);
        e.Test(RCX, RCX, false);
        e.Ret();
    };
    for (unsigned k = 0; k < 4; ++k) access(kThunkLoad + k, reinterpret_cast<const void*>(h.load), 2, k);
    for (unsigned k = 0; k < 4; ++k) access(kThunkStore + k, reinterpret_cast<const void*>(h.store), 3, k);
    access(kThunkLoadV, reinterpret_cast<const void*>(h.load_v), -1, 0);
    access(kThunkStoreV, reinterpret_cast<const void*>(h.store_v), -1, 0);
    access(kThunkStoreExcl, reinterpret_cast<const void*>(h.store_excl), -1, 0); // (its size comes along)
    for (const bool keep : {false, true}) {
        at[keep ? kThunkInterpKeep : kThunkInterp] = e.size();
        i32 slot = kTempSave + 8;
        if (keep) for (Reg r : kTemps) { e.Store(Mem{RSP, slot}, r, 8); slot += 8; }
        e.Store(Mem{R12, kCurPc}, RAX, 8);
        e.Store(Mem{R12, kCurInst}, RCX, 8);
        call(reinterpret_cast<const void*>(h.interp));
        e.Test(RAX, RAX);
        slot = kTempSave + 8;
        if (keep) for (Reg r : kTemps) { e.Load(r, Mem{RSP, slot}, 8); slot += 8; }
        e.Ret();
    }
}

void StubX64(Emitter& e, size_t& leave_at, const Helpers& h, size_t (&thunks)[kThunks]) {

    for (Reg r : {RBP, RBX, R12, R13, R14, R15, RSI, RDI}) e.Push(r); // (RSI and RDI: Windows keeps them)
    // 8 pushes and the return address: 72 bytes, so an odd number of slots more keeps calls 16-byte aligned
    constexpr i32 frame = kTempSave + 8 * 6 + 8;
    static_assert((72 + frame) % 16 == 0 && frame < 4096);
    e.AluRI(Alu::Sub, RSP, frame);
    e.MovRR(RAX, kArg[2]);
    e.MovRR(R12, kArg[1]);
    e.MovRR(RBX, kArg[0]);
    e.JmpR(RAX);
    leave_at = e.size();
    e.AluRI(Alu::Add, RSP, frame);
    for (Reg r : {RDI, RSI, R15, R14, R13, R12, RBX, RBP}) e.Pop(r);
    e.Ret();
    ThunksX64(e, h, thunks);
}

std::string CompileX64(const Block& blk, const BlockEnv& env, Emitter& e) {
    const Plan plan = MakePlan(blk, CondOk);
    Gen g{blk, plan, e, {}, {}, {}};
    if (!g.Assign()) return "too many values at once";
    const u32 nvals = static_cast<u32>(blk.code.size());

    Label no_budget;
    e.AluMI(Alu::Cmp, Mem{R12, kLeft}, static_cast<i32>(blk.guest_insts));
    e.Jcc(Cond::B, no_budget);

    Label skip;       // the end of the part being passed over
    std::vector<size_t> skip_slow; // the slow paths that go there
    struct Slow { u32 inst; Label entry, back; u32 cur; u64 pc; };
    std::vector<Slow> slow; // the helper calls of memory accesses and SIMD instructions, after the block's own code
    slow.reserve(nvals);
    std::vector<Label> stop_at(blk.guest_insts + 1), interp_stop_at(blk.guest_insts + 1), smc_at(blk.guest_insts + 1);
    std::vector<u64> smc_pc(blk.guest_insts + 1, 0);
    u32 cur = 0;
    u64 cur_pc = blk.pc;
    bool wrote = false; // the current guest instruction stores (natively or through the interpreter)

    auto retire = [&](u32 n) { if (n) e.AluMI(Alu::Sub, Mem{R12, kLeft}, static_cast<i32>(n)); };
    auto leave = [&] { e.JmpM(Mem{R12, kLeave}); };
    auto go = [&](u64 pc) { // on to the block at a known PC
        g.StorePc(pc);
        retire(blk.guest_insts);
        e.MovRI(RAX, reinterpret_cast<u64>(env.link(pc)));
        e.JmpM(Mem{RAX, 0});
    };

    for (u32 i = 0; i < nvals; ++i) {
        const Inst& x = blk.code[i];
        const bool w = x.ty != Ty::I32;
        if (plan.skip[i]) continue;
        switch (x.op) {
        case Opc::GuestInst:
            if (wrote) { // self-modifying code: if the previous instruction wrote translated code, leave here
                e.Load(RCX, Mem{R12, kCodeWritten}, 1);
                e.Test(RCX, RCX, false);
                e.Jcc(Cond::NE, smc_at[x.aux]);
                smc_pc[x.aux] = x.imm;
                wrote = false;
            }
            cur = x.aux; cur_pc = x.imm;
            break;
        case Opc::Const: break; // made where it is used
        case Opc::GetX: case Opc::GetSP: case Opc::GetV: {
            const Reg d = g.Def(i, RAX);
            e.Load(d, Mem{RBX, x.op == Opc::GetX ? XOff(x.aux) : x.op == Opc::GetSP ? kSpOff : VOff(x.aux, x.imm)}, 8);
            g.Done(i, d);
            break;
        }
        case Opc::SetX: case Opc::SetSP: case Opc::SetPC: case Opc::SetV: {
            const Mem at{RBX, x.op == Opc::SetX ? XOff(x.aux) : x.op == Opc::SetSP ? kSpOff : x.op == Opc::SetPC ? kPcOff : VOff(x.aux, x.imm)};
            const size_t before = e.size();
            if (g.IsConst(x.a) && Imm32(g.K(x.a))) e.StoreImm32(at, static_cast<i32>(g.K(x.a)), 8); else e.Store(at, g.Use(x.a, RAX), 8);
            if (g.flags_at == before) g.flags_at = e.size(); // MOV keeps the flags
            break;
        }
        case Opc::GetNZCV: { // the bytes n, z, c, v (0 or 1) to bits 3..0
            const Reg d = g.Def(i, RAX);
            e.Load(d, Mem{RBX, kNzcvOff}, 4);
            e.ImulI(d, d, kSpread, false);
            e.ShiftI(Shift::Shr, d, 24, false);
            e.AluRI(Alu::And, d, 15, false);
            g.Done(i, d);
            break;
        }
        case Opc::SetNZCV: {
            if (blk.code[x.a].op == Opc::Nzcv && plan.skip[x.a]) {
                const u32 f = blk.code[x.a].a;
                const Opc op = blk.code[f].op;
                g.NeedFlags(f);
                e.SetccM(Cond::S, Mem{RBX, kNzcvOff});
                e.SetccM(Cond::E, Mem{RBX, kNzcvOff + 1});
                if (op == Opc::LogicF) { e.StoreImm8(Mem{RBX, kNzcvOff + 2}, 0); e.StoreImm8(Mem{RBX, kNzcvOff + 3}, 0); }
                else { e.SetccM(op == Opc::SubF ? Cond::AE : Cond::B, Mem{RBX, kNzcvOff + 2}); e.SetccM(Cond::O, Mem{RBX, kNzcvOff + 3}); }
                g.FlagsOf(f); // nothing here changed them
                break;
            }
            if (g.IsConst(x.a)) {
                const u32 k = static_cast<u32>(g.K(x.a));
                e.StoreImm32(Mem{RBX, kNzcvOff}, static_cast<i32>((k >> 3 & 1) | (k >> 2 & 1) << 8 | (k >> 1 & 1) << 16 | (k & 1) << 24), 4);
                break;
            }
            e.ImulI(RAX, g.Use(x.a, RAX), kSpread, false);
            e.ShiftI(Shift::Shr, RAX, 3, false);
            e.AluRI(Alu::And, RAX, 0x01010101, false);
            e.Store(Mem{RBX, kNzcvOff}, RAX, 4);
            break;
        }
        case Opc::Add: { // LEA adds without a move first
            const Reg d = g.Def(i, RAX);
            const bool ra = !g.IsConst(x.a) && g.loc[x.a] != kNoReg;
            if (w && ra && g.loc[x.a] != d) {
                if (g.IsConst(x.b) && Imm32(g.K(x.b))) { e.Lea(d, Mem{g.loc[x.a], static_cast<i32>(g.K(x.b))}); g.Done(i, d); break; }
                if (!g.IsConst(x.b) && g.loc[x.b] != kNoReg && g.loc[x.b] != d) { e.Lea(d, Mem{g.loc[x.a], 0, g.loc[x.b], 0}); g.Done(i, d); break; }
            }
            g.Binary(Alu::Add, d, x.a, x.b, w);
            g.Done(i, d);
            break;
        }
        case Opc::Sub: case Opc::And: case Opc::Or: case Opc::Xor: {
            static const Alu map[] = {Alu::Sub, Alu::And, Alu::Or, Alu::Xor};
            const Reg d = g.Def(i, RAX);
            g.Binary(map[static_cast<int>(x.op) - static_cast<int>(Opc::Sub)], d, x.a, x.b, w);
            g.Done(i, d);
            break;
        }
        case Opc::AndNot: { g.Ld(RCX, x.b); e.Not(RCX, w); const Reg a = g.Use(x.a, RAX); e.AluRR(Alu::And, RCX, a, w); const Reg d = g.Def(i, RCX); if (d != RCX) e.MovRR(d, RCX); g.Done(i, d); break; }
        case Opc::Not: { const Reg d = g.Def(i, RAX); g.Ld(d, x.a); e.Not(d, w); g.Done(i, d); break; } // (32-bit forms clear the upper half)
        case Opc::Neg: { const Reg d = g.Def(i, RAX); g.Ld(d, x.a); e.Neg(d, w); g.Done(i, d); break; }
        case Opc::Mul: {
            const Reg d = g.Def(i, RAX);
            if (g.IsConst(x.b) && (!w || Imm32(g.K(x.b)))) e.ImulI(d, g.Use(x.a, RAX), static_cast<i32>(g.K(x.b)), w);
            else { const Reg m = g.Use(x.b, RCX); if (m == d && (g.IsConst(x.a) || g.loc[x.a] != d)) e.Imul(d, g.Use(x.a, RAX), w); else { g.Ld(d, x.a); e.Imul(d, m, w); } }
            g.Done(i, d);
            break;
        }
        case Opc::Shl: case Opc::Lshr: case Opc::Ashr: case Opc::Ror: {
            static const Shift map[] = {Shift::Shl, Shift::Shr, Shift::Sar, Shift::Ror};
            const Shift op = map[static_cast<int>(x.op) - static_cast<int>(Opc::Shl)];
            Reg d = g.Def(i, RAX);
            if (g.IsConst(x.b)) { g.Ld(d, x.a); if (const u8 n = static_cast<u8>(g.K(x.b) & (w ? 63 : 31))) e.ShiftI(op, d, n, w); else if (!w) e.MovRR(d, d, false); g.Done(i, d); break; }
            g.Ld(RCX, x.b);
            g.Ld(RAX, x.a);
            e.ShiftCl(op, RAX, w);
            if (!w) e.MovRR(RAX, RAX, false); // (a shift by 0 leaves the upper half alone: it is zero already, but say so)
            if (d != RAX) e.MovRR(d, RAX);
            g.Done(i, d);
            break;
        }
        case Opc::UMulHi: case Opc::SMulHi: {
            const Reg m = g.Use(x.b, RCX);
            g.Ld(RAX, x.a);
            if (x.op == Opc::UMulHi) e.Mul(m); else e.ImulRdx(m);
            const Reg d = g.Def(i, RDX);
            if (d != RDX) e.MovRR(d, RDX);
            g.Done(i, d);
            break;
        }
        case Opc::UDiv: case Opc::SDiv: {
            // AArch64: x / 0 = 0; INT_MIN / -1 = INT_MIN (x86 would trap), and x / -1 = -x in general
            Label zero, done, minus1;
            g.Ld(RCX, x.b); g.Ld(RAX, x.a);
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
            e.Jmp(done);
            if (x.op == Opc::SDiv) { e.Bind(minus1); e.Neg(RAX, w); e.Jmp(done); }
            e.Bind(zero);
            e.AluRR(Alu::Xor, RAX, RAX, false);
            e.Bind(done);
            const Reg d = g.Def(i, RAX);
            if (!w) e.MovRR(d, RAX, false); else if (d != RAX) e.MovRR(d, RAX);
            g.Done(i, d);
            break;
        }
        case Opc::SExt8: case Opc::SExt16: case Opc::SExt32: {
            const Reg d = g.Def(i, RAX);
            e.Movsx(d, g.Use(x.a, RAX), x.op == Opc::SExt8 ? 1 : x.op == Opc::SExt16 ? 2 : 4);
            if (!w) e.MovRR(d, d, false);
            g.Done(i, d);
            break;
        }
        case Opc::ZExt8: { const Reg d = g.Def(i, RAX); e.Movzx8(d, g.Use(x.a, RAX)); g.Done(i, d); break; }
        case Opc::ZExt16: { const Reg d = g.Def(i, RAX); e.Movzx16(d, g.Use(x.a, RAX)); g.Done(i, d); break; }
        case Opc::ZExt32: { const Reg d = g.Def(i, RAX); e.MovRR(d, g.Use(x.a, RAX), false); g.Done(i, d); break; }
        case Opc::AddF: case Opc::SubF: {
            const Reg d = g.Def(i, RAX);
            if (plan.last[i] > i || g.flags[i] >= 0) {
                g.Binary(x.op == Opc::AddF ? Alu::Add : Alu::Sub, d, x.a, x.b, w);
                const bool store = g.loc[i] == kNoReg && g.slot[i] >= 0;
                if (store) g.Done(i, d); // (MOV keeps the flags)
                g.FlagsOf(i);
                if (g.flags[i] >= 0) g.PackFlags(i);
            }
            break;
        }
        case Opc::AdcF: case Opc::SbcF: {
            g.Ld(RDX, x.c); g.Ld(RCX, x.b); g.Ld(RAX, x.a);
            if (x.op == Opc::SbcF) e.AluRI(Alu::Xor, RDX, 1, false); // x86 borrow = NOT carry
            e.Neg(RDX);                                              // CF = (RDX != 0)
            e.AluRR(x.op == Opc::AdcF ? Alu::Adc : Alu::Sbb, RAX, RCX, w);
            const Reg d = g.Def(i, RAX);
            if (d != RAX) e.MovRR(d, RAX);
            g.Done(i, d);
            if (g.flags[i] >= 0) g.PackFlags(i);
            break;
        }
        case Opc::LogicF: {
            const Reg a = g.Use(x.a, RAX), d = g.Def(i, a);
            if (d != a) e.MovRR(d, a);
            g.Done(i, d);
            e.Test(d, d, w);
            g.FlagsOf(i);
            if (g.flags[i] >= 0) g.PackFlags(i);
            break;
        }
        case Opc::Nzcv: { const Reg d = g.Def(i, RAX); e.Load(d, Gen::Slot(g.flags[x.a]), 8); g.Done(i, d); break; }
        case Opc::Clz: {
            const unsigned bits = w ? 64 : 32;
            const Reg a = g.Use(x.a, RCX);
            e.MovRI(RAX, 2 * bits - 1);
            e.Bsr(RDX, a, w); // (0: ZF, RDX undefined)
            e.Cmov(Cond::E, RDX, RAX, false);
            e.AluRI(Alu::Xor, RDX, static_cast<i32>(bits - 1), false);
            const Reg d = g.Def(i, RDX);
            if (d != RDX) e.MovRR(d, RDX);
            g.Done(i, d);
            break;
        }
        case Opc::ByteSwap: { const Reg d = g.Def(i, RAX); g.Ld(d, x.a); e.Bswap(d, w); g.Done(i, d); break; }
        case Opc::Crc32: {
            g.Ld(RCX, x.b);
            g.Ld(RAX, x.a);
            const i32 table = static_cast<i32>(offsetof(JitContext, crc)) + (x.aux & 4 ? 1024 : 0);
            for (unsigned n = 1u << (x.aux & 3); n--;) {
                e.MovRR(RDX, RAX, false);
                e.AluRR(Alu::Xor, RDX, RCX, false);
                e.Movzx8(RDX, RDX);
                e.ShiftI(Shift::Shr, RAX, 8, false);
                e.AluRM(Alu::Xor, RAX, Mem{R12, table, RDX, 2}, false);
                if (n) e.ShiftI(Shift::Shr, RCX, 8);
            }
            const Reg d = g.Def(i, RAX);
            if (d != RAX) e.MovRR(d, RAX, false);
            g.Done(i, d);
            break;
        }
        case Opc::Atomic: {
            wrote = true;
            slow.push_back({i, {}, {}, cur, cur_pc});
            Slow& s = slow.back();
            const cpu::Inst& in = *reinterpret_cast<const cpu::Inst*>(x.imm);
            const unsigned size = 1u << in.size;
            const bool cas = in.op == cpu::Op::CompareSwap;
            // the address as for a store (below); what is not aligned goes to the interpreter, too
            const Reg a = g.Use(x.a, RCX);
            if (size > 1) { e.TestI(a, static_cast<i32>(size - 1), false); e.Jcc(Cond::NE, s.entry); }
            e.MovRR(RDX, a, false);
            e.ShiftI(Shift::Shr, RDX, 12 - 4, false);
            e.AluRI(Alu::And, RDX, static_cast<i32>((kTlbEntries - 1) << 4), false);
            e.MovRR(RAX, a);
            e.AluRI(Alu::And, RAX, -4096);
            e.AluRM(Alu::Cmp, RAX, Mem{R12, kTlbWrite, RDX, 0});
            e.Jcc(Cond::NE, s.entry);
            e.Load(RDX, Mem{R12, kTlbWrite + 8, RDX, 0}, 8);
            e.Lea(RDX, Mem{RDX, 0, a, 0});
            const Mem at{RDX, 0};
            if (cas) {
                g.Ld(RCX, x.b);
                g.Ld(RAX, x.c);
                e.LockCmpxchg(at, RCX, size);
            } else if (in.opc == 0 || in.opc == 8) {
                g.Ld(RAX, x.b);
                if (in.opc) e.Xchg(at, RAX, size); else e.LockXadd(at, RAX, size);
            } else {
                Label again;
                e.Load(RAX, at, size);
                e.Bind(again);
                g.Ld(RCX, x.b);
                e.AluRR(in.opc == 1 ? Alu::And : in.opc == 2 ? Alu::Xor : Alu::Or, RCX, RAX);
                e.LockCmpxchg(at, RCX, size);
                e.Jcc(Cond::NE, again);
            }
            if (const unsigned r = cas ? in.rm : in.rd; r != 31) {
                if (size == 1) e.Movzx8(RAX, RAX); else if (size == 2) e.Movzx16(RAX, RAX); else if (size == 4) e.MovRR(RAX, RAX, false);
                e.Store(Mem{RBX, XOff(static_cast<u8>(r))}, RAX, 8);
            }
            e.Bind(s.back);
            break;
        }
        case Opc::GetSpecial: { const Reg d = g.Def(i, RAX); e.Load(d, Mem{RBX, static_cast<i32>(x.aux ? offsetof(State, tpidrro_el0) : offsetof(State, tpidr_el0))}, 8); g.Done(i, d); break; }
        case Opc::SetExcl:
            e.Store(Mem{RBX, offsetof(State, excl_addr)}, g.Use(x.a, RAX), 8);
            e.StoreImm8(Mem{RBX, offsetof(State, excl_size)}, x.aux);
            e.StoreImm8(Mem{RBX, offsetof(State, excl_valid)}, 1);
            e.Store(Mem{RBX, offsetof(State, excl_value)}, g.Use(x.b, RAX), 8);
            break;
        case Opc::Fence: if (x.aux == kFenceFull) e.LockOrStackTop(); break; // (x86-64 keeps every other order itself)
        case Opc::ClearExcl: e.StoreImm8(Mem{RBX, offsetof(State, excl_valid)}, 0); break;
        case Opc::ExclHolds: { // (the size is not 0)
            const Reg a = g.Use(x.a, RCX);
            e.AluRM(Alu::Cmp, a, Mem{RBX, offsetof(State, excl_addr)});
            e.Setcc(Cond::E, RAX);
            e.Load(RDX, Mem{RBX, offsetof(State, excl_size)}, 1);
            e.AluRI(Alu::Cmp, RDX, x.aux, false);
            e.Setcc(Cond::E, RDX);
            e.AluRR(Alu::And, RAX, RDX, false);
            e.Load(RDX, Mem{RBX, offsetof(State, excl_valid)}, 1);
            e.AluRR(Alu::And, RAX, RDX, false); // (0 or 1)
            const Reg d = g.Def(i, RAX);
            e.Movzx8(d, RAX);
            g.Done(i, d);
            break;
        }
        case Opc::MoveV:
            e.V({0, 1, 0x10}, 0, 0, Mem{R12, kVtmp + 16 * static_cast<i32>(x.imm - 32)});
            e.V({0, 1, 0x11}, 0, 0, Mem{RBX, VOff(x.aux, 0)});
            break;
        case Opc::Simd: case Opc::SimdIn: case Opc::SimdOut: {
            slow.push_back({i, {}, {}, cur, cur_pc});
            Slow& s = slow.back();
            const Reg r = x.op == Opc::SimdIn ? g.Use(x.a, RDX) : x.op == Opc::SimdOut ? g.Def(i, RDX) : RDX;
            GenerateSimdX64(x.aux & 2 ? *reinterpret_cast<const SimdForm*>(x.imm) : SimdForm{*reinterpret_cast<const cpu::Inst*>(x.imm)}, &e, r, &s.entry, VOff(0, 0), kConsts, env.flush);
            e.Bind(s.back);
            if (x.op == Opc::SimdOut) g.Done(i, r);
            break;
        }
        case Opc::CondHolds: {
            const Reg v = g.Use(x.a, RCX), d = g.Def(i, RAX);
            e.MovRI(RAX, kCondTable[x.aux & 15]);
            e.Bt(RAX, v, false);
            e.Setcc(Cond::B, RAX);
            e.Movzx8(d, RAX);
            g.Done(i, d);
            break;
        }
        case Opc::Select: {
            const Cond c = g.Test(x.a); // the moves below keep the flags
            g.Ld(RAX, x.c);
            const Reg t = g.IsConst(x.b) || g.loc[x.b] == kNoReg ? RCX : g.loc[x.b];
            if (t == RCX) g.Ld(RCX, x.b);
            e.Cmov(c, RAX, t);
            const Reg d = g.Def(i, RAX);
            if (d != RAX) e.MovRR(d, RAX);
            g.Done(i, d);
            break;
        }
        case Opc::GetField: { const Reg d = g.Def(i, RAX); e.Load(d, Mem{RBX, kFields[x.aux].at}, 1u << kFields[x.aux].log2); g.Done(i, d); break; }
        case Opc::SetField: {
            const Mem at{RBX, kFields[x.aux].at};
            const size_t before = e.size();
            if (g.IsConst(x.a) && kFields[x.aux].log2 == 0) e.StoreImm8(at, static_cast<u8>(g.K(x.a))); else e.Store(at, g.Use(x.a, RAX), 1u << kFields[x.aux].log2);
            if (g.flags_at == before) g.flags_at = e.size(); // MOV keeps the flags
            break;
        }
        case Opc::GetS: { const Reg d = g.Def(i, RAX); e.Load(d, Mem{RBX, VOff(0, 0) + 4 * x.aux}, 4); g.Done(i, d); break; }
        case Opc::SetS: if (g.IsConst(x.a)) e.StoreImm32(Mem{RBX, VOff(0, 0) + 4 * x.aux}, static_cast<i32>(g.K(x.a)), 4); else e.Store(Mem{RBX, VOff(0, 0) + 4 * x.aux}, g.Use(x.a, RAX), 4); break;
        case Opc::SkipUnless: { const Cond c = g.Test(x.a); e.Jcc(Not(c), skip); break; }
        case Opc::InterpIf: {
            const Cond c = g.Test(x.a);
            wrote = true;
            slow.push_back({i, {}, {}, cur, cur_pc});
            skip_slow.push_back(slow.size() - 1);
            e.Jcc(c, slow.back().entry);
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
            e.MovRI(RCX, x.imm); // the host address of the decoded instruction (or 0)
            g.Call(kThunkInterp, cur_pc);
            e.Jcc(Cond::NE, interp_stop_at[cur]);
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
            Label none;
            if (excl) { g.Ld(RAX, x.c); e.Test(RAX, RAX, false); e.Jcc(Cond::E, none); }
            const i32 size = vector ? 16 : (pair ? 2 : 1) << x.aux, tlb = load ? kTlbRead : kTlbWrite;
            const Reg a = g.Use(x.a, RCX);
            if (excl && size > 1) { e.MovRR(RDX, a, false); e.AluRI(Alu::And, RDX, size - 1, false); e.Jcc(Cond::NE, s.entry); } // (a fault)
            e.MovRR(RDX, a, false);
            e.ShiftI(Shift::Shr, RDX, 12 - 4, false); // the page's number, times the size of an entry
            e.AluRI(Alu::And, RDX, static_cast<i32>((kTlbEntries - 1) << 4), false);
            e.Lea(RAX, Mem{a, size - 1});
            e.AluRI(Alu::And, RAX, -4096);
            e.AluRM(Alu::Cmp, RAX, Mem{R12, tlb, RDX, 0});
            e.Jcc(Cond::NE, s.entry);
            e.Load(RDX, Mem{R12, tlb + 8, RDX, 0}, 8);
            const Mem at{RDX, 0, a, 0};
            if (vector) { // (MOVUPS, also without AVX: SSE's encoding)
                const Mem v = x.aux < 32 ? Mem{RBX, VOff(x.aux, 0)} : Mem{R12, kVtmp + 16 * (x.aux - 32)};
                e.Movups(0, load ? at : v);
                e.MovupsStore(load ? v : at, 0);
                e.Bind(s.back);
            } else if (pair) {
                const u32 one = 1u << x.aux;
                e.Lea(RDX, at);
                if (load) {
                    const Reg d = g.Def(i, RAX), d2 = g.Def(i + 1, RCX);
                    e.Load(d, Mem{RDX, 0}, one);
                    e.Load(d2, Mem{RDX, static_cast<i32>(one)}, one);
                    e.Bind(s.back);
                    g.Done(i, d);
                    g.Done(i + 1, d2);
                } else {
                    e.Store(Mem{RDX, 0}, g.Use(x.b, RAX), one);
                    e.Store(Mem{RDX, static_cast<i32>(one)}, g.Use(x.c, RAX), one);
                    e.Bind(s.back);
                }
            } else if (excl) {
                e.Lea(RDX, at);
                const Reg v = g.Use(x.b, RCX);
                e.Load(RAX, Mem{RBX, offsetof(State, excl_value)}, 8);
                e.LockCmpxchg(Mem{RDX, 0}, v, static_cast<unsigned>(size));
                e.Setcc(Cond::E, RAX);
                e.Movzx8(RAX, RAX);
                e.Bind(none); // (RAX is 0)
                const Reg d = g.Def(i, RAX);
                if (d != RAX) e.MovRR(d, RAX);
                e.Bind(s.back);
                g.Done(i, d);
            } else if (load) {
                const Reg d = g.Def(i, RAX);
                e.Load(d, at, static_cast<unsigned>(size));
                e.Bind(s.back);
                g.Done(i, d);
            } else {
                e.Store(at, g.Use(x.b, RAX), static_cast<unsigned>(size));
                e.Bind(s.back);
            }
            break;
        }
        case Opc::Exit:
            switch (plan.leave) {
            case Plan::Unknown: retire(blk.guest_insts); leave(); break;
            case Plan::Direct: go(plan.target); break;
            case Plan::Either: {
                Label other;
                const Cond c = g.Test(blk.code[plan.exit_select].a);
                e.Jcc(Not(c), other);
                go(plan.target);
                e.Bind(other);
                go(plan.target_else);
                break;
            }
            case Plan::Indirect: { // (SetPC has stored it)
                if (!env.link_computed) { retire(blk.guest_insts); leave(); break; }
                Label miss;
                e.Load(RCX, Mem{RBX, kPcOff}, 8);
                retire(blk.guest_insts);
                e.MovRR(RAX, RCX, false);
                e.ShiftI(Shift::Shl, RAX, env.aarch32 ? 3 : 2, false);
                e.AluRI(Alu::And, RAX, static_cast<i32>((kFastEntries - 1) * 16), false); // (pc >> 2) % entries, 16 bytes each
                if (env.aarch32) {
                    e.Load(RDX, Mem{RBX, offsetof(State, thumb)}, 1);
                    e.Lea(RDX, Mem{RDX, 4 + env.key_low, RDX, 0});
                    e.ShiftI(Shift::Shl, RDX, 60);
                    e.AluRR(Alu::Or, RCX, RDX);
                } else if (env.key_high) {
                    e.MovRI(RDX, env.key_high);
                    e.AluRR(Alu::Or, RCX, RDX);
                }
                e.AluRM(Alu::Add, RAX, Mem{R12, kFast});
                e.AluRM(Alu::Cmp, RCX, Mem{RAX, 0});
                e.Jcc(Cond::NE, miss);
                e.JmpM(Mem{RAX, 8});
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
        if (x.op == Opc::Simd || x.op == Opc::SimdIn || x.op == Opc::SimdOut || x.op == Opc::InterpIf) { // the interpreter runs it; no value may be lost
            const SimdForm* form = x.op != Opc::InterpIf && x.aux & 2 ? reinterpret_cast<const SimdForm*>(x.imm) : nullptr;
            e.MovRI(RCX, form ? form->interp : x.imm);
            g.Call(kThunkInterpKeep, s.pc);
            if (x.op == Opc::InterpIf) e.Jcc(Cond::NE, interp_stop_at[s.cur]);
            if (x.op == Opc::SimdOut && form) e.Load(g.Def(s.inst, RDX), Mem{RBX, VOff(0, 0) + 4 * form->out}, 4);
            else if (x.op == Opc::SimdOut) e.Load(g.Def(s.inst, RDX), Mem{RBX, XOff(reinterpret_cast<const cpu::Inst*>(x.imm)->rd)}, 8);
            e.Jmp(s.back);
            continue;
        }
        if (x.op == Opc::Atomic) {
            e.MovRI(RCX, x.imm);
            g.Call(kThunkInterp, s.pc);
            e.Jcc(Cond::NE, interp_stop_at[s.cur]);
            e.Jmp(s.back);
            continue;
        }
        if (x.op == Opc::LoadPair || x.op == Opc::StorePair) { // one after the other
            const bool load = x.op == Opc::LoadPair;
            const Mem first{RSP, kTempSave}, address{RSP, kTempSave + 8}, second{RSP, kTempSave + 16};
            g.Ld(RAX, x.a);
            e.Store(address, RAX, 8);
            if (!load) { g.Ld(RAX, x.b); e.Store(first, RAX, 8); g.Ld(RAX, x.c); e.Store(second, RAX, 8); }
            for (int k = 0; k < 2; ++k) {
                e.Load(kArg[1], address, 8);
                if (k) e.AluRI(Alu::Add, kArg[1], 1 << x.aux);
                if (!load) e.Load(kArg[2], k ? second : first, 8);
                g.Call((load ? kThunkLoad : kThunkStore) + x.aux, s.pc);
                e.Jcc(Cond::NE, stop_at[s.cur]);
                if (load && !k) e.Store(first, RAX, 8);
            }
            if (load) {
                const Reg d = g.Def(s.inst, RAX), d2 = g.Def(s.inst + 1, RCX);
                if (d2 != RAX) e.MovRR(d2, RAX);
                e.Load(d, first, 8);
            }
            e.Jmp(s.back);
            continue;
        }
        const bool load = x.op == Opc::Load || x.op == Opc::LoadV, vector = x.op == Opc::LoadV || x.op == Opc::StoreV;
        // the arguments: values in argument registers first, without losing the other one
        const Reg want_a = kArg[1], want_v = kArg[2];
        if (!load && !vector) {
            const Reg a = g.IsConst(x.a) || g.loc[x.a] == kNoReg ? RCX : g.loc[x.a];
            // RAX takes the value, then the address goes to its place, then the value
            const Reg v = g.Use(x.b, RAX);
            if (v != RAX) e.MovRR(RAX, v);
            if (a == RCX) g.Ld(want_a, x.a); else if (a != want_a) e.MovRR(want_a, a);
            e.MovRR(want_v, RAX);
        } else g.Ld(want_a, x.a);
        if (vector) e.Lea(kArg[2], x.aux < 32 ? Mem{RBX, VOff(x.aux, 0)} : Mem{R12, kVtmp + 16 * (x.aux - 32)});
        else if (x.op == Opc::StoreExcl) e.MovRI(kArg[3], x.aux);
        g.Call(vector ? (load ? kThunkLoadV : kThunkStoreV) : x.op == Opc::StoreExcl ? kThunkStoreExcl : (load ? kThunkLoad : kThunkStore) + x.aux, s.pc);
        e.Jcc(Cond::NE, stop_at[s.cur]);
        if (x.op == Opc::Load || x.op == Opc::StoreExcl) if (const Reg d = g.Def(s.inst, RAX); d != RAX) e.MovRR(d, RAX);
        e.Jmp(s.back);
    }
    // early exits: a fault stops before instruction k (k retired); an interpreter stop returns n:
    // n - 1 further instructions retired (the interpreted one, if it completed)
    for (u32 k = 0; k <= blk.guest_insts; ++k) {
        if (!stop_at[k].fixups.empty()) { e.Bind(stop_at[k]); retire(k); leave(); }
        if (!interp_stop_at[k].fixups.empty()) {
            e.Bind(interp_stop_at[k]);
            e.AluRI(Alu::Add, RAX, static_cast<i32>(k) - 1);
            e.AluMR(Alu::Sub, Mem{R12, kLeft}, RAX);
            leave();
        }
        if (!smc_at[k].fixups.empty()) { // k instructions retired; continue at instruction k (retranslated)
            e.Bind(smc_at[k]);
            g.StorePc(smc_pc[k]);
            retire(k);
            leave();
        }
    }
    e.Bind(no_budget); // nothing done; the PC is this block's already
    leave();
    return g.ok ? "" : "internal: a condition the host cannot test";
}

} // namespace nexus::jit
