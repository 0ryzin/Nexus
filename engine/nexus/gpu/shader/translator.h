// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader translation: the Maxwell translator, which the Ampere one (ampere_translate.cpp) builds on: the
// IR helpers, attributes, textures, images and memory are the same machine's. Original NEXUS code. Private to the two.
//
// Modifier bit positions are hardware encoding facts, checked against envydis's descriptions of
// the same instructions (docs/stage2/SHADERS.md, "Instruction coverage").
#pragma once
#include "gpu/shader/translate.h"
#include "gpu/shader/draw_value.h"
#include "gpu/shader/global_bases.h"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <map>
#include <unordered_map>
#include <optional>
#include <set>

namespace nexus::gpu::shader {

using namespace ir;

namespace {

std::string Hex(u64 v) { char b[24]; std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v)); return b; }

class Translator {
public:
    Translator(Program& p, const ShaderHeader* hdr = nullptr, u32 local_bytes = 0, u32 shared_bytes = 0, const ImageShapes& images = {})
        : p_(p), shapes_(images), hdr_(hdr), local_bytes_(hdr ? hdr->LocalMemorySize() : local_bytes), shared_bytes_(hdr ? hdr->shared_bytes : shared_bytes) {}

    // ---- emission ------------------------------------------------------------------------------
    u32 Emit(Opcode op, Type t, std::initializer_list<u32> args = {}, u32 imm = 0, u32 aux = 0) {
        Inst in;
        in.op = op;
        in.type = t;
        in.imm = imm;
        in.aux = aux;
        in.guest_offset = offset_;
        for (u32 a : args) in.args[in.nargs++] = a;
        p_.insts.push_back(in);
        const u32 id = static_cast<u32>(p_.insts.size() - 1);
        block_->code.push_back(id);
        return id;
    }
    // An instruction with an effect outside the registers: under a guard, done only when it holds.
    u32 Effect(Opcode op, Type t, std::vector<u32> args, u32 imm = 0, u32 aux = 0) {
        if (guard_) args.push_back(*guard_);
        const u32 id = Emit(op, t, {}, imm, aux);
        for (u32 a : args) p_.insts[id].args[p_.insts[id].nargs++] = a;
        p_.insts[id].guarded = guard_.has_value();
        return id;
    }
    Type TypeOf(u32 v) const { return p_.insts[v].type; }
    u32 ImmU(u32 v) { return Emit(Opcode::Imm, Type::U32, {}, v); }
    u32 ImmF(u32 bits) { return Emit(Opcode::Imm, Type::F32, {}, bits); }
    u32 ImmB(bool b) { return Emit(Opcode::Imm, Type::U1, {}, b); }
    u32 F(u32 v) { return TypeOf(v) == Type::F32 ? v : Emit(Opcode::BitcastToF32, Type::F32, {v}); }
    u32 U(u32 v) { return TypeOf(v) == Type::U32 ? v : Emit(Opcode::BitcastToU32, Type::U32, {v}); }

    u32 Reg(u32 r) {
        if (r == 255) return ImmU(0);
        if (laneid_.count(r)) Unsupported("the lane id (R" + std::to_string(r) + ") read other than as the tessellation coordinate's vertex");
        if (auto it = rro_.find(r); it != rro_.end() && !rro_read_ok_)
            p_.notes.push_back("an RRO result (R" + std::to_string(r) + ") read at " + Hex(offset_) + " by something other than MUFU: it gets the value as it was");
        p_.regs_used[r] = true;
        const u32 v = Emit(Opcode::GetReg, Type::U32, {}, r);
        if (const auto it = reg_value_.find(r); it != reg_value_.end()) read_value_[v] = it->second;
        return v;
    }
    u32 Pred(u32 pr, bool neg = false) {
        u32 v;
        if (pr == 7) v = ImmB(true);
        else { p_.preds_used[pr] = true; v = Emit(Opcode::GetPred, Type::U1, {}, pr); }
        return neg ? Emit(Opcode::LNot, Type::U1, {v}) : v;
    }
    // Writes honour the instruction's guard: under a guard the old value is kept when it fails.
    void SetReg(u32 r, u32 v) {
        reg_value_.erase(r);
        if (r != 255) v = U(v);
        if (!guard_ && r != 255) if (const auto c = ConstValue(v)) reg_value_[r] = *c;
        rro_.erase(r);
        shfl_.erase(r);
        laneid_.erase(r);
        for (auto it = shfl_.begin(); it != shfl_.end();) it = it->second.first == r ? shfl_.erase(it) : std::next(it);
        if (r == 255) return;
        p_.regs_used[r] = true;
        v = U(v);
        if (guard_) v = Emit(Opcode::Select, Type::U32, {*guard_, v, Emit(Opcode::GetReg, Type::U32, {}, r)});
        Emit(Opcode::SetReg, Type::Void, {v}, r);
    }
    void SetPred(u32 pr, u32 v) {
        if (pr == 7) return;
        p_.preds_used[pr] = true;
        if (guard_) v = Emit(Opcode::Select, Type::U1, {*guard_, v, Emit(Opcode::GetPred, Type::U1, {}, pr)});
        Emit(Opcode::SetPred, Type::Void, {v}, pr);
    }
    u32 CbufSlots() const { return hdr_ ? static_cast<u32>(p_.cbufs_used.size()) : 8; } // that a computed slot can be (a compute launch binds 8)
    u32 Cbuf(u32 index, u32 offset) {
        p_.cbufs_used[index] = true;
        return Emit(Opcode::GetCbuf, Type::U32, {ImmU(offset)}, index);
    }

    // ---- reporting --------------------------------------------------------------------------
    bool Unsupported(const std::string& what) {
        p_.unsupported.push_back({offset_, insn_.raw, std::string(Name()) + " at " + Hex(offset_) + ": " + what});
        return false;
    }
    bool RejectBit(unsigned bit, const char* what) { return insn_.Bit(bit) ? Unsupported(what) : true; }
    void Ftz(unsigned bit) {
        if (insn_.Bit(bit)) p_.notes.push_back(std::string(Name()) + " at " + Hex(offset_) + ": flush-to-zero not applied (denormals kept)");
    }

    // ---- operands -----------------------------------------------------------------------------
    // Second source of the two-source forms: register, constant buffer, or immediate.
    std::optional<u32> src_b_, src_b_hi_; // the next one's, when insn_ does not say it (and the high word of 64 bits)
    u32 SrcB(bool is_float) {
        if (src_b_) return *src_b_;
        switch (insn_.form) {
        case Form::Reg: return Reg(insn_.rb);
        case Form::Cbuf: return Cbuf(insn_.cbuf_index, insn_.cbuf_offset);
        case Form::Imm: return is_float ? ImmF(insn_.FloatImm()) : ImmU(insn_.imm);
        case Form::Imm32: return is_float ? ImmF(insn_.imm) : ImmU(insn_.imm);
        case Form::RegCbuf: return Cbuf(insn_.cbuf_index, insn_.cbuf_offset);
        default: return ImmU(0);
        }
    }
    // Third source of the three-source forms (FFMA): register 39, except the RegCbuf form where
    // the constant buffer is the third source and register 39 the second.
    u32 SrcC() { return insn_.form == Form::RegCbuf ? Cbuf(insn_.cbuf_index, insn_.cbuf_offset) : Reg(insn_.rc); }
    u32 SrcBofFma() { return insn_.form == Form::RegCbuf ? Reg(insn_.rb) : SrcB(true); }
    u32 FMod(u32 v, bool abs, bool neg) {
        v = F(v);
        if (abs) v = Emit(Opcode::FAbs, Type::F32, {v});
        if (neg) v = Emit(Opcode::FNeg, Type::F32, {v});
        return v;
    }
    u32 Sat(u32 v, bool sat) { return sat ? Emit(Opcode::FSaturate, Type::F32, {v}) : v; }
    bool RoundingDefault(unsigned lo) {
        static const char* names[] = {"", "round towards minus infinity", "round towards plus infinity", "round towards zero"};
        const u32 r = insn_.Bits(lo, 2);
        // (Vulkan has no such mode for a single operation: the last bit can differ. The Lichii compiler does the same.)
        if (r) p_.notes.push_back(std::string(Name()) + " at " + Hex(offset_) + ": " + names[r] + " done as round to nearest");
        return true;
    }
    u32 Logic(u32 bop, u32 a, u32 b) {
        const Opcode op = bop == 0 ? Opcode::LAnd : bop == 1 ? Opcode::LOr : Opcode::LXor;
        return Emit(op, Type::U1, {a, b});
    }

    // ---- instructions -------------------------------------------------------------------------
    bool Fadd() {
        if (!RejectBit(47, "condition-code write") || !RoundingDefault(39)) return false;
        Ftz(44);
        const u32 a = FMod(Reg(insn_.ra), insn_.Bit(46), insn_.Bit(48));
        const u32 b = FMod(SrcB(true), insn_.Bit(49), insn_.Bit(45));
        SetReg(insn_.rd, Sat(Emit(Opcode::FAdd, Type::F32, {a, b}), insn_.Bit(50)));
        return true;
    }
    bool Fadd32i() {
        if (!RejectBit(52, "condition-code write")) return false;
        Ftz(55);
        const u32 a = FMod(Reg(insn_.ra), insn_.Bit(54), insn_.Bit(56));
        const u32 b = FMod(ImmF(insn_.imm), insn_.Bit(57), insn_.Bit(53));
        SetReg(insn_.rd, Emit(Opcode::FAdd, Type::F32, {a, b}));
        return true;
    }
    bool FmulMode(unsigned lo) { // 0 none, 1 ftz, 2 fmz
        const u32 m = insn_.Bits(lo, 2);
        if (m == 3) return Unsupported("multiply mode 3");
        if (m == 1) Ftz(lo);
        fmz_ = m == 2;
        return true;
    }
    // .FMZ: a zero operand makes the product +0, whatever the other (infinity, NaN). The sign of
    // that zero is not documented; +0 is assumed (docs/stage2/SHADERS.md).
    u32 ZeroOperand(u32 a, u32 b) {
        const u32 z = ImmF(0);
        return Emit(Opcode::LOr, Type::U1, {Emit(Opcode::FCmp, Type::U1, {a, z}, F_Eq), Emit(Opcode::FCmp, Type::U1, {b, z}, F_Eq)});
    }
    u32 Mul(u32 a, u32 b) {
        const u32 p = Emit(Opcode::FMul, Type::F32, {a, b});
        return fmz_ ? Emit(Opcode::Select, Type::F32, {ZeroOperand(a, b), ImmF(0), p}) : p;
    }
    u32 Fma(u32 a, u32 b, u32 c) {
        const u32 r = Emit(Opcode::FFma, Type::F32, {a, b, c});
        return fmz_ ? Emit(Opcode::Select, Type::F32, {ZeroOperand(a, b), Emit(Opcode::FAdd, Type::F32, {ImmF(0), c}), r}) : r;
    }
    bool Fmul() {
        if (!RejectBit(47, "condition-code write") || !RoundingDefault(39) || !FmulMode(44)) return false;
        const u32 scale = insn_.Bits(41, 3); // none, D2, D4, D8, M8, M4, M2: the product times 1/2, 1/4, 1/8, 8, 4 or 2
        if (scale == 7) return Unsupported("result scale 7");
        static constexpr float kScale[7] = {1.0f, 0.5f, 0.25f, 0.125f, 8.0f, 4.0f, 2.0f};
        u32 a = F(Reg(insn_.ra));
        if (scale) a = Emit(Opcode::FMul, Type::F32, {a, ImmF(std::bit_cast<u32>(kScale[scale]))}); // (on an operand, as the Lichii compiler does: past the ends of the range the two differ)
        const u32 b = FMod(SrcB(true), false, insn_.Bit(48));
        SetReg(insn_.rd, Sat(Mul(a, b), insn_.Bit(50)));
        return true;
    }
    bool Fmul32i() {
        if (!RejectBit(52, "condition-code write") || !FmulMode(53)) return false;
        const u32 a = F(Reg(insn_.ra));
        SetReg(insn_.rd, Sat(Mul(a, ImmF(insn_.imm)), insn_.Bit(55)));
        return true;
    }
    bool Ffma() {
        if (!RejectBit(47, "condition-code write") || !RoundingDefault(51) || !FmulMode(53)) return false;
        const u32 a = F(Reg(insn_.ra));
        const u32 b = FMod(SrcBofFma(), false, insn_.Bit(48));
        const u32 c = FMod(SrcC(), false, insn_.Bit(49));
        SetReg(insn_.rd, Sat(Fma(a, b, c), insn_.Bit(50)));
        return true;
    }
    bool Ffma32i() {
        if (!RejectBit(52, "condition-code write") || !FmulMode(53)) return false;
        const u32 a = FMod(Reg(insn_.ra), false, insn_.Bit(56));
        const u32 c = FMod(Reg(insn_.rd), false, insn_.Bit(57)); // the addend is the destination register
        SetReg(insn_.rd, Sat(Fma(a, ImmF(insn_.imm), c), insn_.Bit(55)));
        return true;
    }
    // ---- doubles: pairs of registers (fields as the 32-bit instructions' of the same shape) ----
    struct Pair { u32 lo, hi; };
    Pair RegPair(u32 r) { return {U(RegAt(r, 0)), U(RegAt(r, 1))}; }
    Pair CbufPair() { return {Cbuf(insn_.cbuf_index, insn_.cbuf_offset), Cbuf(insn_.cbuf_index, insn_.cbuf_offset + 4)}; }
    Pair SrcB64(bool is_float) {
        if (src_b_) return {U(*src_b_), U(src_b_hi_.value_or(*src_b_))};
        switch (insn_.form) {
        case Form::Reg: return RegPair(insn_.rb);
        case Form::Cbuf: case Form::RegCbuf: return CbufPair();
        default: // the 20 bits of the immediate: a double's highest, or a signed integer
            if (is_float) return {ImmU(0), ImmU(insn_.FloatImm())};
            return {ImmU(insn_.imm), ImmU(static_cast<u32>(static_cast<i32>(insn_.imm) >> 31))};
        }
    }
    Pair DMod(Pair v, bool abs, bool neg) {
        if (abs) v.hi = U(Opcode::And, {v.hi, ImmU(0x7FFFFFFF)});
        if (neg) v.hi = U(Opcode::Xor, {v.hi, ImmU(0x80000000)});
        return v;
    }
    u32 Wide1(u32 op, std::initializer_list<u32> args, u32 high = 0) { return Emit(Opcode::Wide, Type::U32, args, op, high); }
    Pair Wide2(u32 op, std::initializer_list<u32> args) { return {Wide1(op, args, 0), Wide1(op, args, 1)}; }
    void SetPair(Pair v) { SetReg(insn_.rd, v.lo); if (insn_.rd < 254) SetReg(insn_.rd + 1, v.hi); }
    bool Dadd() {
        if (!RejectBit(47, "condition-code write") || !RoundingDefault(39)) return false;
        const Pair a = DMod(RegPair(insn_.ra), insn_.Bit(46), insn_.Bit(48)), b = DMod(SrcB64(true), insn_.Bit(49), insn_.Bit(45));
        SetPair(Wide2(W_FAdd, {a.lo, a.hi, b.lo, b.hi}));
        return true;
    }
    bool Dmul() {
        if (!RejectBit(47, "condition-code write") || !RoundingDefault(39)) return false;
        const Pair a = RegPair(insn_.ra), b = DMod(SrcB64(true), false, insn_.Bit(48));
        SetPair(Wide2(W_FMul, {a.lo, a.hi, b.lo, b.hi}));
        return true;
    }
    bool Dfma() {
        if (!RejectBit(47, "condition-code write") || !RoundingDefault(50)) return false;
        const bool rc = insn_.form == Form::RegCbuf;
        const Pair a = RegPair(insn_.ra), b = DMod(rc ? RegPair(insn_.Bits(39, 8)) : SrcB64(true), false, insn_.Bit(48));
        const Pair c = DMod(rc ? CbufPair() : RegPair(insn_.Bits(39, 8)), false, insn_.Bit(49));
        SetPair(Wide2(W_FFma, {a.lo, a.hi, b.lo, b.hi, c.lo, c.hi}));
        return true;
    }
    bool Dmnmx() {
        if (!RejectBit(47, "condition-code write")) return false;
        const Pair a = DMod(RegPair(insn_.ra), insn_.Bit(46), insn_.Bit(48)), b = DMod(SrcB64(true), insn_.Bit(49), insn_.Bit(45));
        const u32 min = Pred(insn_.Bits(39, 3), insn_.Bit(42));
        const Pair lo = Wide2(W_FMin, {a.lo, a.hi, b.lo, b.hi}), hi = Wide2(W_FMax, {a.lo, a.hi, b.lo, b.hi});
        SetPair({Sel(min, lo.lo, hi.lo), Sel(min, lo.hi, hi.hi)});
        return true;
    }
    bool Dcmp(bool to_register) { // DSET, DSETP
        const u32 bop = insn_.Bits(45, 2);
        if (bop == 3) return Unsupported("combining operation 3");
        const Pair a = DMod(RegPair(insn_.ra), insn_.Bit(to_register ? 54 : 7), insn_.Bit(43)), b = DMod(SrcB64(true), insn_.Bit(44), insn_.Bit(to_register ? 53 : 6));
        const u32 r = Emit(Opcode::WideCmp, Type::U1, {a.lo, a.hi, b.lo, b.hi}, insn_.Bits(48, 4));
        if (!to_register) { Setp(r, bop); return true; }
        SetWithFlags(Sel(Logic(bop, r, Pred(insn_.Bits(39, 3), insn_.Bit(42))), ImmU(insn_.Bit(52) ? 0x3F800000u : 0xFFFFFFFFu), ImmU(0)));
        return true;
    }
    bool Fmnmx() {
        if (!RejectBit(47, "condition-code write")) return false;
        Ftz(44);
        const u32 a = FMod(Reg(insn_.ra), insn_.Bit(46), insn_.Bit(48));
        const u32 b = FMod(SrcB(true), insn_.Bit(49), insn_.Bit(45));
        const u32 sel = Pred(insn_.Bits(39, 3), insn_.Bit(42)); // true: minimum
        const u32 mn = Emit(Opcode::FMin, Type::F32, {a, b});
        const u32 mx = Emit(Opcode::FMax, Type::F32, {a, b});
        SetReg(insn_.rd, Emit(Opcode::Select, Type::F32, {sel, mn, mx}));
        return true;
    }
    bool Mufu() {
        const u32 fn = insn_.Bits(20, 4);
        Opcode op;
        switch (fn) {
        case 3: op = Opcode::FLog2; break;
        case 4: op = Opcode::FRcp; break;
        case 5: op = Opcode::FRsq; break;
        case 8: op = Opcode::FSqrt; break;
        case 0: case 1: case 2: {
            // MUFU.SIN/COS/EX2 take RRO's output. Together (RRO.SINCOS + MUFU.SIN is what compilers emit
            // for sin(x)) they compute the function of RRO's input. RRO's own output format is not modelled:
            // here RRO hands its input on and MUFU takes it as it is, so the two need not stand together (as in
            // the Lichii compiler). Nothing else may read RRO's result.
            rro_read_ok_ = true;
            const u32 x = FMod(Reg(insn_.ra), insn_.Bit(46), insn_.Bit(48));
            rro_read_ok_ = false;
            const u32 r = Emit(fn == 0 ? Opcode::FCos : fn == 1 ? Opcode::FSin : Opcode::FExp2, Type::F32, {x});
            SetReg(insn_.rd, Sat(r, insn_.Bit(50)));
            return true;
        }
        default: return Unsupported("function " + std::to_string(fn));
        }
        const u32 a = FMod(Reg(insn_.ra), insn_.Bit(46), insn_.Bit(48));
        SetReg(insn_.rd, Sat(Emit(op, Type::F32, {a}), insn_.Bit(50)));
        return true;
    }
    bool Fsetp() {
        const u32 bop = insn_.Bits(45, 2);
        if (bop == 3) return Unsupported("combining operation 3");
        Ftz(47);
        const u32 a = FMod(Reg(insn_.ra), insn_.Bit(7), insn_.Bit(43));
        const u32 b = FMod(SrcB(true), insn_.Bit(44), insn_.Bit(6));
        const u32 r = Emit(Opcode::FCmp, Type::U1, {a, b}, insn_.Bits(48, 4));
        Setp(r, bop);
        return true;
    }
    bool Isetp() {
        const u32 bop = insn_.Bits(45, 2);
        if (bop == 3) return Unsupported("combining operation 3");
        const u32 a = Reg(insn_.ra);
        const u32 b = SrcB(false);
        const u32 cond = insn_.Bits(49, 3) | (insn_.Bit(48) ? static_cast<u32>(kIcmpSigned) : 0u);
        Setp(insn_.Bit(43) ? CompareExtended(cond, a, b) : Emit(Opcode::ICmp, Type::U1, {a, b}, cond), bop);
        return true;
    }
    // ---- the scalar video instructions (operand fields: envydis; meaning: the PTX ISA's vadd, vmad, ...) ----
    // An operand: a byte, a half or the whole of a register, or a 16-bit constant (b only), widened by its own sign.
    bool VideoOperand(u32 r, u32 field, bool sign, u32& v, bool& word) {
        word = false;
        const u32 part = insn_.Bits(field, 3);
        if (part == 7) return Unsupported("video operand size 7");
        v = RegAt(r, 0);
        if (part == 6) { word = true; return true; }
        const u32 bits = part < 4 ? 8 : 16, at = part < 4 ? 8 * part : 16 * (part - 4);
        v = U(sign ? Opcode::ShrS : Opcode::ShrU, {U(Opcode::Shl, {v, ImmU(32 - bits - at)}), ImmU(32 - bits)});
        return true;
    }
    bool Video() {
        const Op op = insn_.op;
        const bool sa = insn_.Bit(48), sb = insn_.Bit(49);
        u32 a = 0, b = 0;
        bool wa = false, wb = false;
        if (op != Op::VSETP && op != Op::VSET && !RejectBit(47, "condition-code write")) return false;
        if (!VideoOperand(insn_.Bits(8, 8), 36, sa, a, wa)) return false;
        if (insn_.Bit(50)) { if (!VideoOperand(insn_.Bits(20, 8), 28, sb, b, wb)) return false; }
        else b = ImmU(sb ? static_cast<u32>(static_cast<i32>(insn_.Bits(20, 16) << 16) >> 16) : insn_.Bits(20, 16));
        // both fit a signed 32-bit integer, or are read the same way
        const bool wide = (wa && !sa) || (wb && !sb), is_signed = sa || sb;
        const auto both = [&] { return !(wide && is_signed) || Unsupported("operands of different signs, one of them unsigned 32-bit"); };
        const u32 cs = wide ? 0u : static_cast<u32>(kIcmpSigned);
        if (op == Op::VMAD) {
            if (insn_.Bits(53, 2)) return Unsupported("VMAD with a negated product or addend (.PO)");
            if (insn_.Bit(55)) return Unsupported("VMAD.SAT");
            const u32 shift = insn_.Bits(51, 2);
            if (shift == 3) return Unsupported("VMAD scale 3");
            if (shift && (wa || wb)) return Unsupported("VMAD of 32-bit operands, scaled");
            // the sum before the scaling must not lose a carry: halves scaled, then the parts' own carry added
            const u32 product = U(Opcode::IMul, {a, b}), c = RegAt(insn_.Bits(39, 8), 0);
            u32 v = U(Opcode::IAdd, {product, c});
            if (shift) { // (product + c) >> n, over 33 bits
                const u32 n = shift == 1 ? 7 : 15, low = ImmU((1u << n) - 1);
                const Opcode down = is_signed ? Opcode::ShrS : Opcode::ShrU;
                const u32 carry = U(Opcode::ShrU, {U(Opcode::IAdd, {U(Opcode::And, {product, low}), U(Opcode::And, {c, low})}), ImmU(n)});
                v = U(Opcode::IAdd, {U(Opcode::IAdd, {U(down, {product, ImmU(n)}), U(down, {c, ImmU(n)})}), carry});
            }
            SetReg(insn_.rd, v);
            return true;
        }
        u32 v = 0;
        bool dest_signed = insn_.Bit(54);
        switch (op) {
        case Op::VADD:
            if (insn_.Bits(56, 2)) return Unsupported("VADD with a negated operand");
            v = U(Opcode::IAdd, {a, b});
            break;
        case Op::VABSDIFF: {
            if (!both()) return false;
            const u32 d = U(Opcode::IAdd, {a, U(Opcode::INeg, {b})});
            v = Sel(Cmp(I_Lt | cs, a, b), U(Opcode::INeg, {d}), d);
            break;
        }
        case Op::VMNMX:
            if (!both()) return false;
            v = Sel(Cmp((insn_.Bit(56) ? I_Gt : I_Lt) | cs, a, b), a, b);
            break;
        default: { // VSET, VSETP
            if (!both()) return false;
            const u32 cond = insn_.Bits(43, 2) | insn_.Bits(47, 1) << 2;
            const u32 r = Cmp(cond | cs, a, b);
            if (op == Op::VSETP) {
                const u32 bop = insn_.Bits(45, 2);
                if (bop == 3) return Unsupported("combining operation 3");
                Setp(r, bop);
                return true;
            }
            v = Sel(r, ImmU(1), ImmU(0));
            dest_signed = is_signed;
            break;
        }
        }
        if (op != Op::VSET && insn_.Bit(55)) { // .SAT to the result's 32 bits
            if (wa || wb) return Unsupported("a saturating video instruction of 32-bit operands");
            if (!dest_signed) v = Sel(Cmp(I_Lt | kIcmpSigned, v, ImmU(0)), ImmU(0), v);
        }
        const u32 c = RegAt(insn_.Bits(39, 8), 0), ds = dest_signed ? static_cast<u32>(kIcmpSigned) : 0u;
        const auto merge = [&](u32 mask, u32 at) { return U(Opcode::Or, {U(Opcode::And, {c, ImmU(~(mask << at))}), U(Opcode::Shl, {U(Opcode::And, {v, ImmU(mask)}), ImmU(at)})}); };
        switch (insn_.Bits(51, 3)) { // the second operation, with c
        case 0: v = merge(0xFFFF, 16); break;
        case 1: v = merge(0xFFFF, 0); break;
        case 2: v = merge(0xFF, 0); break;
        case 3: v = merge(0xFF, 16); break;
        case 4: v = U(Opcode::IAdd, {v, c}); break;
        case 5: v = Sel(Cmp(I_Lt | ds, v, c), v, c); break;
        case 6: v = Sel(Cmp(I_Gt | ds, v, c), v, c); break;
        default: break;
        }
        SetReg(insn_.rd, v);
        return true;
    }
    // P[3:5] = r BOP c; P[0:2] = !r BOP c, with c the predicate in bits 39..42.
    void Setp(u32 r, u32 bop) {
        const u32 c = Pred(insn_.Bits(39, 3), insn_.Bit(42));
        const u32 p = Logic(bop, r, c);
        const u32 q = Logic(bop, Emit(Opcode::LNot, Type::U1, {r}), c);
        SetPred(insn_.Bits(3, 3), p);
        SetPred(insn_.Bits(0, 3), q);
    }
    // The condition codes (predicates 8..11: ir.h). Written under the guard, as predicates are.
    void SetLogicFlags(u32 v) { // of a result without a carry
        SetPred(kFlagCarry, ImmB(false));
        SetPred(kFlagZero, Emit(Opcode::ICmp, Type::U1, {v, ImmU(0)}, I_Eq));
        SetPred(kFlagSign, Emit(Opcode::ICmp, Type::U1, {v, ImmU(0)}, I_Lt | kIcmpSigned));
        SetPred(kFlagOverflow, ImmB(false));
    }
    // The result of an instruction without a carry, and with .CC (bit 47) what it does to the flags (as the Lichii compiler
    // has it for the comparisons that write a register: zero when false, negative for all ones).
    void SetWithFlags(u32 v) {
        if (insn_.Bit(47)) SetLogicFlags(U(v));
        SetReg(insn_.rd, v);
    }
    // a + b + cin, and what it does to the flags.
    struct Sum { u32 value, carry, overflow; };
    Sum AddWithCarry(u32 a, u32 b, u32 cin) {
        const u32 one = Emit(Opcode::Select, Type::U32, {cin, ImmU(1), ImmU(0)});
        const u32 sum = Emit(Opcode::IAdd, Type::U32, {Emit(Opcode::IAdd, Type::U32, {a, b}), one});
        // carry out: the sum wrapped below a, or equals a with a carry in (b all ones)
        const u32 below = Emit(Opcode::ICmp, Type::U1, {sum, a}, I_Lt);
        const u32 same = Emit(Opcode::LAnd, Type::U1, {cin, Emit(Opcode::ICmp, Type::U1, {sum, a}, I_Eq)});
        const u32 carry = Emit(Opcode::LOr, Type::U1, {below, same});
        // overflow: both operands' signs differ from the sum's
        const u32 v = Emit(Opcode::And, Type::U32, {Emit(Opcode::Xor, Type::U32, {a, sum}), Emit(Opcode::Xor, Type::U32, {b, sum})});
        return {sum, carry, Emit(Opcode::ICmp, Type::U1, {v, ImmU(0)}, I_Lt | kIcmpSigned)};
    }
    // The integer additions. A negated operand counts as its complement plus one (plus the carry in
    // instead, with .X), as a subtraction does; .PO adds one. .CC writes the flags; with .X as well,
    // the zero flag stays set only if it was (so that a pair of additions sets the flags of the
    // 64-bit result: NEXUS's reading of what the pair is for). Saturation is to the signed range.
    bool AddInteger(u32 a, u32 b, bool neg_a, bool neg_b, bool plus_one, bool cc, bool x, bool sat) {
        if (neg_a && neg_b) return Unsupported("both operands negated");
        if (plus_one && x) return Unsupported(".PO with .X");
        if (neg_a) { std::swap(a, b); neg_b = true; }
        if (!cc && !x && !sat && !plus_one) {
            if (neg_b) b = Emit(Opcode::INeg, Type::U32, {b});
            SetReg(insn_.rd, Emit(Opcode::IAdd, Type::U32, {a, b}));
            return true;
        }
        const u32 cin = x ? Pred(kFlagCarry) : ImmB(neg_b || plus_one);
        if (neg_b) b = Emit(Opcode::Not, Type::U32, {b});
        const Sum r = AddWithCarry(a, b, cin);
        u32 v = r.value;
        if (sat) // an overflowed sum has the wrong sign: positive means both operands were negative
            v = Emit(Opcode::Select, Type::U32, {r.overflow, Emit(Opcode::Select, Type::U32, {Emit(Opcode::ICmp, Type::U1, {v, ImmU(0)}, I_Lt | kIcmpSigned),
                                                 ImmU(0x7FFFFFFF), ImmU(0x80000000)}), v});
        if (cc) {
            u32 z = Emit(Opcode::ICmp, Type::U1, {v, ImmU(0)}, I_Eq);
            if (x) z = Emit(Opcode::LAnd, Type::U1, {z, Pred(kFlagZero)});
            SetPred(kFlagCarry, r.carry);
            SetPred(kFlagZero, z);
            SetPred(kFlagSign, Emit(Opcode::ICmp, Type::U1, {v, ImmU(0)}, I_Lt | kIcmpSigned));
            SetPred(kFlagOverflow, r.overflow);
        }
        SetReg(insn_.rd, v);
        return true;
    }
    bool Iadd() {
        const bool po = insn_.Bit(48) && insn_.Bit(49);
        return AddInteger(Reg(insn_.ra), SrcB(false), insn_.Bit(49) && !po, insn_.Bit(48) && !po, po, insn_.Bit(47), insn_.Bit(43), insn_.Bit(50));
    }
    bool Iadd32i() {
        const bool po = ((insn_.raw >> 55) & 0x1FF) == 0x3B; // 0x1D80 encoding
        return AddInteger(Reg(insn_.ra), ImmU(insn_.imm), !po && insn_.Bit(56), false, po, insn_.Bit(52), insn_.Bit(53), insn_.Bit(54));
    }
    // A comparison that continues one of the low words (ISETP.X, ISET.X): the low words were
    // subtracted with IADD.CC, and this subtracts the high ones with the borrow (NEXUS's reading of
    // .X, from what 64-bit comparisons need; not described in public documents).
    u32 CompareExtended(u32 cond, u32 a, u32 b) {
        const Sum d = AddWithCarry(a, Emit(Opcode::Not, Type::U32, {b}), Pred(kFlagCarry));
        const u32 eq = Emit(Opcode::LAnd, Type::U1, {Emit(Opcode::ICmp, Type::U1, {d.value, ImmU(0)}, I_Eq), Pred(kFlagZero)});
        const u32 sign = Emit(Opcode::ICmp, Type::U1, {d.value, ImmU(0)}, I_Lt | kIcmpSigned);
        const u32 lt = cond & kIcmpSigned ? Emit(Opcode::LXor, Type::U1, {sign, d.overflow}) : Emit(Opcode::LNot, Type::U1, {d.carry});
        u32 v = ImmB(false);
        if (cond & 1) v = Emit(Opcode::LOr, Type::U1, {v, lt});
        if (cond & 2) v = Emit(Opcode::LOr, Type::U1, {v, eq});
        if (cond & 4) v = Emit(Opcode::LOr, Type::U1, {v, Emit(Opcode::LNot, Type::U1, {Emit(Opcode::LOr, Type::U1, {lt, eq})})});
        return v;
    }
    // A condition-code test (the names are envytools'): of the flags as an integer instruction leaves them.
    bool CcTest(u32 code, u32& out) {
        auto flag = [&](u32 f, bool neg = false) { return Pred(f, neg); };
        auto land = [&](u32 a, u32 b) { return Emit(Opcode::LAnd, Type::U1, {a, b}); };
        auto lor = [&](u32 a, u32 b) { return Emit(Opcode::LOr, Type::U1, {a, b}); };
        auto lnot = [&](u32 a) { return Emit(Opcode::LNot, Type::U1, {a}); };
        auto lt = [&] { return Emit(Opcode::LXor, Type::U1, {flag(kFlagSign), flag(kFlagOverflow)}); };
        switch (code) {
        case 0x00: out = ImmB(false); return true;                                         // F
        case 0x01: out = Emit(Opcode::LXor, Type::U1, {land(flag(kFlagSign), flag(kFlagZero, true)), flag(kFlagOverflow)}); return true; // LT (sign and zero together: a NaN)
        case 0x02: out = land(flag(kFlagZero), flag(kFlagSign, true)); return true;           // EQ
        case 0x03: out = lor(lt(), flag(kFlagZero)); return true;                          // LE
        case 0x04: out = lnot(lor(lt(), flag(kFlagZero))); return true;                    // GT
        case 0x05: out = flag(kFlagZero, true); return true;                               // NE
        case 0x06: out = lnot(lt()); return true;                                          // GE
        // the same for numbers that may not be ordered (sign and zero together: a NaN), as the Lichii compiler has them
        case 0x07: out = lor(flag(kFlagSign, true), flag(kFlagZero, true)); return true;      // NUM
        case 0x08: out = land(flag(kFlagSign), flag(kFlagZero)); return true;                 // NAN
        case 0x09: out = lt(); return true;                                                   // LTU
        case 0x0A: out = flag(kFlagZero); return true;                                        // EQU
        case 0x0B: out = lor(lt(), flag(kFlagZero)); return true;                             // LEU
        case 0x0C: out = Emit(Opcode::LXor, Type::U1, {flag(kFlagSign, true), lor(flag(kFlagZero), flag(kFlagOverflow))}); return true; // GTU
        case 0x0D: out = lor(flag(kFlagSign), flag(kFlagZero, true)); return true;            // NEU
        case 0x0E: out = Emit(Opcode::LXor, Type::U1, {lor(flag(kFlagSign, true), flag(kFlagZero)), flag(kFlagOverflow)}); return true; // GEU
        case 0x0F: out = ImmB(true); return true;                                          // T
        case 0x10: out = flag(kFlagOverflow, true); return true;                           // OFF
        case 0x11: out = flag(kFlagCarry, true); return true;                              // LO
        case 0x12: out = flag(kFlagSign, true); return true;                               // SFF
        case 0x13: out = lor(flag(kFlagCarry, true), flag(kFlagZero)); return true;        // LS
        case 0x14: out = land(flag(kFlagCarry), flag(kFlagZero, true)); return true;       // HI
        case 0x15: out = flag(kFlagSign); return true;                                     // SFT
        case 0x16: out = flag(kFlagCarry); return true;                                    // HS
        case 0x17: out = flag(kFlagOverflow); return true;                                 // OFT
        case 0x1E: out = lor(flag(kFlagSign), flag(kFlagZero)); return true;               // RLE
        case 0x1F: out = land(flag(kFlagSign, true), flag(kFlagZero, true)); return true;  // RGT
        default: return Unsupported("condition-code test " + Hex(code) + " (clip masks)");
        }
    }
    // MOV's mask: all four, or 1, which compilers write as well and the Lichii compiler takes for the whole register.
    // Other masks: a bit for each byte that is written.
    void MovLanes(u32 mask, u32 v) {
        if (mask == 0xF || mask == 1) return SetReg(insn_.rd, v);
        if (mask == 0) return;
        u32 bytes = 0;
        for (u32 k = 0; k < 4; ++k) if (mask >> k & 1) bytes |= 0xFFu << (8 * k);
        SetReg(insn_.rd, U(Opcode::Or, {U(Opcode::And, {v, ImmU(bytes)}), U(Opcode::And, {Reg(insn_.rd), ImmU(~bytes)})}));
    }
    bool Mov() {
        MovLanes(insn_.Bits(39, 4), SrcB(false));
        return true;
    }
    bool Mov32i() {
        MovLanes(insn_.Bits(12, 4), ImmU(insn_.imm));
        return true;
    }
    bool Sel() {
        const u32 c = Pred(insn_.Bits(39, 3), insn_.Bit(42));
        const u32 a = Reg(insn_.ra), b = SrcB(false);
        SetReg(insn_.rd, Emit(Opcode::Select, Type::U32, {c, a, b}));
        return true;
    }
    bool Lop32i() {
        if (!RejectBit(57, "extended (.X)")) return false;
        u32 a = Reg(insn_.ra), b = ImmU(insn_.imm);
        if (insn_.Bit(55)) a = Emit(Opcode::Not, Type::U32, {a});
        if (insn_.Bit(56)) b = Emit(Opcode::Not, Type::U32, {b});
        const u32 op = insn_.Bits(53, 2);
        const u32 r = op == 3 ? b : Emit(op == 0 ? Opcode::And : op == 1 ? Opcode::Or : Opcode::Xor, Type::U32, {a, b});
        if (insn_.Bit(52)) SetLogicFlags(r);
        SetReg(insn_.rd, r);
        return true;
    }

    // ---- integer, logic and conversion instructions ----------------------------------------------
    u32 U(Opcode op, std::initializer_list<u32> args, u32 imm = 0) { return Emit(op, Type::U32, args, imm); }
    u32 Cmp(u32 cond, u32 a, u32 b) { return Emit(Opcode::ICmp, Type::U1, {a, b}, cond); }
    u32 Sel(u32 c, u32 a, u32 b) { return Emit(Opcode::Select, Type::U32, {c, a, b}); }
    // (1 << len) - 1, all ones for len >= 32
    u32 LowMask(u32 len) {
        return Sel(Cmp(I_Ge, len, ImmU(32)), ImmU(0xFFFFFFFF), U(Opcode::IAdd, {U(Opcode::Shl, {ImmU(1), len}), ImmU(0xFFFFFFFF)}));
    }
    bool NoCcNoX(unsigned x_bit) { return RejectBit(47, "condition-code write") && (x_bit == 0 || RejectBit(x_bit, "extended (.X)")); }
    bool Shl() {
        if (!RejectBit(43, "extended (.X)")) return false;
        u32 n = SrcB(false);
        if (insn_.Bit(39)) n = U(Opcode::And, {n, ImmU(31)}); // .W: the amount wraps
        SetWithFlags(U(Opcode::Shl, {Reg(insn_.ra), n}));  // otherwise 32 and more give 0
        return true;
    }
    u32 Reversed(u32 v) { // its bits the other way round
        for (const auto [mask, n] : {std::pair<u32, u32>{0x55555555, 1}, {0x33333333, 2}, {0x0F0F0F0F, 4}, {0x00FF00FF, 8}, {0x0000FFFF, 16}})
            v = U(Opcode::Or, {U(Opcode::And, {U(Opcode::ShrU, {v, ImmU(n)}), ImmU(mask)}), U(Opcode::Shl, {U(Opcode::And, {v, ImmU(mask)}), ImmU(n)})});
        return v;
    }
    bool Shr() {
        if (!RejectBit(44, "extended (.X)")) return false;
        u32 n = SrcB(false);
        if (insn_.Bit(39)) n = U(Opcode::And, {n, ImmU(31)});
        SetWithFlags(U(insn_.Bit(48) ? Opcode::ShrS : Opcode::ShrU, {insn_.Bit(40) ? Reversed(Reg(insn_.ra)) : Reg(insn_.ra), n}));
        return true;
    }
    // The .T/.Z/.NZ predicate result of LOP and LOP3 (into the predicate in bits 48..50).
    void LogicPredicate(u32 mode, u32 r) {
        const u32 v = mode == 0 ? ImmB(false) : mode == 1 ? ImmB(true) : Cmp(mode == 2 ? I_Eq : I_Ne, r, ImmU(0));
        SetPred(insn_.Bits(48, 3), v);
    }
    bool Lop() {
        if (!RejectBit(43, "extended (.X)")) return false;
        u32 a = Reg(insn_.ra), b = SrcB(false);
        if (insn_.Bit(39)) a = U(Opcode::Not, {a});
        if (insn_.Bit(40)) b = U(Opcode::Not, {b});
        const u32 op = insn_.Bits(41, 2);
        const u32 r = op == 3 ? b : U(op == 0 ? Opcode::And : op == 1 ? Opcode::Or : Opcode::Xor, {a, b});
        if (insn_.Bit(47)) SetLogicFlags(r);
        SetReg(insn_.rd, r);
        LogicPredicate(insn_.Bits(44, 2), r);
        return true;
    }
    // LOP3: the register form has the table in bits 35..28, .X 38 and the predicate result; the
    // constant-buffer and immediate forms have the table in bits 55..48 (envydis).
    bool Lop3() {
        const bool reg = insn_.form == Form::Reg;
        if (insn_.form == Form::Imm ? false : !RejectBit(reg ? 38 : 56, "extended (.X)")) return false;
        const u32 lut = reg ? insn_.Bits(28, 8) : insn_.Bits(48, 8);
        const u32 b = reg ? Reg(insn_.rb) : insn_.form == Form::Imm ? ImmU(insn_.imm) : Cbuf(insn_.Bits(34, 5), insn_.Bits(20, 14) * 4);
        const u32 a = Reg(insn_.ra), c = Reg(insn_.Bits(39, 8));
        u32 r = ImmU(0);
        const auto both = [&](u32 x, u32 y) { return U(Opcode::And, {x, y}); };
        const auto either = [&](u32 x, u32 y) { return U(Opcode::Or, {x, y}); };
        const auto choose = [&](u32 mask, u32 x, u32 y) { return either(both(x, mask), both(y, U(Opcode::Not, {mask}))); };
        bool plain = true;
        switch (lut) { // the usual ones as what they are (a = 0xF0, b = 0xCC, c = 0xAA)
        case 0xF0: r = a; break; case 0xCC: r = b; break; case 0xAA: r = c; break;
        case 0xC0: r = both(a, b); break; case 0xA0: r = both(a, c); break; case 0x88: r = both(b, c); break; case 0x80: r = both(both(a, b), c); break;
        case 0xFC: r = either(a, b); break; case 0xFA: r = either(a, c); break; case 0xEE: r = either(b, c); break; case 0xFE: r = either(either(a, b), c); break;
        case 0xEA: r = either(both(a, b), c); break; case 0xEC: r = either(both(a, c), b); break; case 0xF8: r = either(both(b, c), a); break;
        case 0xA8: r = both(either(a, b), c); break; case 0xC8: r = both(either(a, c), b); break; case 0xE0: r = both(either(b, c), a); break;
        case 0xE2: r = choose(b, a, c); break; case 0xE4: r = choose(c, a, b); break; case 0xCA: r = choose(a, b, c); break;
        case 0x3C: r = U(Opcode::Xor, {a, b}); break; case 0x5A: r = U(Opcode::Xor, {a, c}); break; case 0x66: r = U(Opcode::Xor, {b, c}); break; case 0x96: r = U(Opcode::Xor, {U(Opcode::Xor, {a, b}), c}); break;
        default: plain = false;
        }
        u32 na = 0, nb = 0, nc = 0;
        if (!plain) { na = U(Opcode::Not, {a}); nb = U(Opcode::Not, {b}); nc = U(Opcode::Not, {c}); }
        for (u32 i = 0; i < 8 && !plain; ++i) // bit i of the table: a = bit 2, b = bit 1, c = bit 0 of i
            if (lut >> i & 1) r = U(Opcode::Or, {r, U(Opcode::And, {U(Opcode::And, {i & 4 ? a : na, i & 2 ? b : nb}), i & 1 ? c : nc})});
        SetWithFlags(r);
        if (reg) LogicPredicate(insn_.Bits(36, 2), r);
        return true;
    }
    // IADD3: a + b + c, each possibly negated or (register form) one of its halves; .LS and .RS
    // shift the first sum.
    bool Iadd3() {
        const bool cc = insn_.Bit(47), x = insn_.Bit(48);
        u32 a = Reg(insn_.ra), b = SrcB(false), c = Reg(insn_.Bits(39, 8));
        if (insn_.form == Form::Reg) {
            auto part = [&](u32 v, u32 sel) { return sel == 1 ? U(Opcode::And, {v, ImmU(0xFFFF)}) : sel == 2 ? U(Opcode::ShrU, {v, ImmU(16)}) : v; };
            if (insn_.Bits(35, 2) == 3 || insn_.Bits(33, 2) == 3 || insn_.Bits(31, 2) == 3 || insn_.Bits(37, 2) == 3) return Unsupported("operand selection 3");
            a = part(a, insn_.Bits(35, 2)); b = part(b, insn_.Bits(33, 2)); c = part(c, insn_.Bits(31, 2));
        }
        if (insn_.Bit(51)) a = U(Opcode::INeg, {a});
        if (insn_.Bit(50)) b = U(Opcode::INeg, {b});
        if (insn_.Bit(49)) c = U(Opcode::INeg, {c});
        const u32 shift = insn_.form == Form::Reg ? insn_.Bits(37, 2) : 0;
        if (cc || x) { // (the carries of the two additions fit one flag as long as no more than one of them carries, as in a 64-bit sum of sizes)
            if (shift || (cc && x)) return Unsupported("three operands with a shift or both .CC and .X");
            const Sum one = AddWithCarry(a, b, x ? Pred(kFlagCarry) : ImmB(false)), two = AddWithCarry(one.value, c, ImmB(false));
            if (cc) {
                SetLogicFlags(two.value);
                SetPred(kFlagCarry, Emit(Opcode::LOr, Type::U1, {one.carry, two.carry}));
                SetPred(kFlagOverflow, Emit(Opcode::LXor, Type::U1, {one.overflow, two.overflow}));
            }
            SetReg(insn_.rd, two.value);
            return true;
        }
        u32 r;
        if (shift == 1) { // .RS: the sum's 33 bits (the Lichii compiler; found with games there)
            const Sum s = AddWithCarry(a, b, ImmB(false));
            r = U(Opcode::Or, {U(Opcode::ShrU, {s.value, ImmU(16)}), Sel(s.carry, ImmU(0x10000), ImmU(0))});
        } else r = U(Opcode::IAdd, {a, b});
        if (shift == 2) r = U(Opcode::Shl, {r, ImmU(16)});
        SetReg(insn_.rd, U(Opcode::IAdd, {r, c}));
        return true;
    }
    bool Imul() {
        const bool wide = insn_.op == Op::IMUL32I;
        if (!RejectBit(wide ? 52 : 47, "condition-code write")) return false;
        const bool sa = insn_.Bit(wide ? 54 : 40), sb = insn_.Bit(wide ? 55 : 41), hi = insn_.Bit(wide ? 53 : 39);
        return Multiply(Reg(insn_.ra), wide ? ImmU(insn_.imm) : SrcB(false), sa, sb, hi, ImmU(0));
    }
    // The low or high word of a 64-bit product, plus c.
    bool Multiply(u32 a, u32 b, bool sa, bool sb, bool hi, u32 c) {
        u32 r;
        if (!hi) r = U(Opcode::IMul, {a, b});
        else if (sa == sb) r = U(Opcode::IMulHi, {a, b}, sa);
        else { // signed by unsigned: the unsigned high word, less the other operand where the signed one is negative
            const u32 s = sa ? a : b, u = sa ? b : a;
            r = U(Opcode::IAdd, {U(Opcode::IMulHi, {a, b}, 0), U(Opcode::INeg, {U(Opcode::And, {U(Opcode::ShrS, {s, ImmU(31)}), u})})});
        }
        SetReg(insn_.rd, U(Opcode::IAdd, {r, c}));
        return true;
    }
    bool Iscadd32i() {
        return AddInteger(U(Opcode::Shl, {Reg(insn_.ra), ImmU(insn_.Bits(53, 5))}), ImmU(insn_.imm), false, false, false, insn_.Bit(52), false, false);
    }
    // LEA: (a << n) + b; LEA.HI: the high word of ((c:a) << n), plus b. A negated a counts as the
    // complement plus one of the shifted value. .CC and .X chain the two into a 64-bit address.
    bool Lea() {
        const bool hi = insn_.op == Op::LEA_HI, cb = insn_.form == Form::Cbuf;
        if (insn_.Bits(48, 3) != 7) return Unsupported("the predicate result");
        const u32 n = hi ? (cb ? insn_.Bits(51, 5) : insn_.Bits(28, 5)) : insn_.Bits(39, 5);
        const bool neg = insn_.Bit(hi ? (cb ? 56 : 37) : 45), x = insn_.Bit(hi ? (cb ? 57 : 38) : 46), cc = insn_.Bit(47);
        u32 v = Reg(insn_.ra);
        const u32 b = SrcB(false);
        if (hi) {
            const u32 c = Reg(insn_.Bits(39, 8));
            v = n ? U(Opcode::Or, {U(Opcode::Shl, {c, ImmU(n)}), U(Opcode::ShrU, {v, ImmU(32 - n)})}) : c;
            if (neg && !x) return Unsupported("negated LEA.HI without .X");
        } else {
            v = U(Opcode::Shl, {v, ImmU(n)});
        }
        return AddInteger(b, v, false, neg, false, cc, x, false);
    }
    // SHF: a 64-bit shift of (c:a) giving one word. From nouveau's use of it for 64-bit shifts:
    // SHF.L gives the high word of (c:a) << n, SHF.R the low word of (c:a) >> n. n is clamped to the
    // width of the type (32 without one, 64 for .U64/.S64) or wraps with .W.
    bool Shf() {
        if (!RejectBit(47, "condition-code write") || !RejectBit(49, "extended (.X)")) return false;
        const bool left = insn_.op == Op::SHF_L, high = insn_.Bit(48), sign = insn_.Bits(37, 2) == 3;
        const u32 type = insn_.Bits(37, 2); // 0 32-bit, 2 u64, 3 s64
        if (type == 1) return Unsupported("type 1");
        const u32 width = type ? 64 : 32;
        const u32 lo = Reg(insn_.ra), hi = Reg(insn_.Bits(39, 8));
        u32 n = insn_.form == Form::Imm ? ImmU(insn_.Bits(20, 6)) : Reg(insn_.rb);
        n = insn_.Bit(50) ? U(Opcode::And, {n, ImmU(width - 1)}) : Sel(Cmp(I_Gt, n, ImmU(width)), ImmU(width), n);
        const u32 back = U(Opcode::IAdd, {ImmU(32), U(Opcode::INeg, {n})}), past = U(Opcode::IAdd, {n, ImmU(static_cast<u32>(-32))});
        const u32 big = Cmp(I_Ge, n, ImmU(32));
        const Opcode right = sign ? Opcode::ShrS : Opcode::ShrU;
        u32 r;
        if (left) {
            if (high) return Unsupported("SHF.L.HI");
            r = Sel(big, U(Opcode::Shl, {lo, past}), U(Opcode::Or, {U(Opcode::Shl, {hi, n}), U(Opcode::ShrU, {lo, back})}));
        } else if (high) { // .HI: the high word of the result
            r = U(right, {hi, n});
        } else {
            r = Sel(big, U(right, {hi, past}), U(Opcode::Or, {U(Opcode::ShrU, {lo, n}), U(Opcode::Shl, {hi, back})}));
        }
        SetReg(insn_.rd, r);
        return true;
    }
    // PRMT, as the PTX documentation describes prmt: b's bytes choose among the eight bytes of (c:a);
    // the modes other than the default use b's low two bits.
    bool Prmt() {
        const u32 mode = insn_.Bits(48, 4);
        const bool rc = insn_.form == Form::RegCbuf;
        const u32 a = Reg(insn_.ra), b = rc ? Reg(insn_.Bits(39, 8)) : SrcB(false), c = rc ? Cbuf(insn_.cbuf_index, insn_.cbuf_offset) : Reg(insn_.Bits(39, 8));
        if (mode > 6) return Unsupported("PRMT mode " + std::to_string(mode));
        SetReg(insn_.rd, Permute(a, b, c, mode));
        return true;
    }
    u32 Permute(u32 a, u32 b, u32 c, u32 mode) { // mode 0..6
        auto pick = [&](u32 index) { // byte `index` (a value, 0..7) of (c:a), in bits 7:0
            const u32 word = Sel(Cmp(I_Ge, index, ImmU(4)), c, a);
            return U(Opcode::And, {U(Opcode::ShrU, {word, U(Opcode::Shl, {U(Opcode::And, {index, ImmU(3)}), ImmU(3)})}), ImmU(0xFF)});
        };
        u32 r = ImmU(0);
        if (mode == 0) {
            for (u32 k = 0; k < 4; ++k) {
                const u32 sel = U(Opcode::And, {U(Opcode::ShrU, {b, ImmU(4 * k)}), ImmU(0xF)});
                u32 byte = pick(U(Opcode::And, {sel, ImmU(7)}));
                const u32 fill = U(Opcode::And, {U(Opcode::INeg, {U(Opcode::ShrU, {byte, ImmU(7)})}), ImmU(0xFF)}); // the sign, eight times
                byte = Sel(Cmp(I_Ge, sel, ImmU(8)), fill, byte);
                r = U(Opcode::Or, {r, U(Opcode::Shl, {byte, ImmU(8 * k)})});
            }
        } else {
            static const u8 kTable[7][4][4] = {{}, // [mode][b's low bits][result byte]
                {{0, 1, 2, 3}, {1, 2, 3, 4}, {2, 3, 4, 5}, {3, 4, 5, 6}},   // F4E
                {{4, 5, 6, 7}, {3, 4, 5, 6}, {2, 3, 4, 5}, {1, 2, 3, 4}},   // B4E
                {{0, 0, 0, 0}, {1, 1, 1, 1}, {2, 2, 2, 2}, {3, 3, 3, 3}},   // RC8
                {{0, 1, 2, 3}, {1, 1, 2, 3}, {2, 2, 2, 3}, {3, 3, 3, 3}},   // ECL
                {{0, 0, 0, 0}, {0, 1, 1, 1}, {0, 1, 2, 2}, {0, 1, 2, 3}},   // ECR
                {{0, 1, 0, 1}, {2, 3, 2, 3}, {0, 1, 0, 1}, {2, 3, 2, 3}}};  // RC16
            const u32 sel = U(Opcode::And, {b, ImmU(3)});
            for (u32 k = 0; k < 4; ++k) {
                u32 packed = 0;
                for (u32 q = 0; q < 4; ++q) packed |= u32{kTable[mode][q][k]} << (4 * q);
                const u32 index = U(Opcode::And, {U(Opcode::ShrU, {ImmU(packed), U(Opcode::Shl, {sel, ImmU(2)})}), ImmU(7)});
                r = U(Opcode::Or, {r, U(Opcode::Shl, {pick(index), ImmU(8 * k)})});
            }
        }
        return r;
    }
    // ICMP, FCMP: a where c compares true with zero, else b (PTX slct).
    bool SelectOnZero(bool is_float) {
        const bool rc = insn_.form == Form::RegCbuf;
        const u32 a = Reg(insn_.ra), b = rc ? Reg(insn_.Bits(39, 8)) : is_float ? U(SrcB(true)) : SrcB(false);
        const u32 c = rc ? Cbuf(insn_.cbuf_index, insn_.cbuf_offset) : Reg(insn_.Bits(39, 8));
        if (is_float) Ftz(47);
        const u32 t = is_float ? Emit(Opcode::FCmp, Type::U1, {F(c), ImmF(0)}, insn_.Bits(48, 4)) : Cmp(insn_.Bits(49, 3) | (insn_.Bit(48) ? kIcmpSigned : 0u), c, ImmU(0));
        SetReg(insn_.rd, Sel(t, a, b));
        return true;
    }
    // FCHK.DIVIDE: whether a / b needs the program's slow division path. NEXUS answers yes where the
    // quick path (a times the reciprocal of b, refined) could leave the normal range: its own limits,
    // since the hardware's are not published; both paths give the quotient.
    bool Fchk() {
        if (insn_.Bits(39, 6)) return Unsupported("a check other than DIVIDE");
        SetPred(insn_.Bits(3, 3), SlowDivide(Reg(insn_.ra), U(SrcB(true))));
        return true;
    }
    u32 SlowDivide(u32 a, u32 b) {
        auto exponent = [&](u32 v) { return U(Opcode::And, {U(Opcode::ShrU, {v, ImmU(23)}), ImmU(0xFF)}); };
        const u32 ea = exponent(a), eb = exponent(b);
        auto outside = [&](u32 v, u32 lo, u32 hi) { return Emit(Opcode::LOr, Type::U1, {Cmp(I_Lt, v, ImmU(lo)), Cmp(I_Gt, v, ImmU(hi))}); };
        const u32 diff = U(Opcode::IAdd, {U(Opcode::IAdd, {ea, ImmU(256)}), U(Opcode::INeg, {eb})});
        return Emit(Opcode::LOr, Type::U1, {outside(eb, 2, 252), Emit(Opcode::LOr, Type::U1, {outside(ea, 24, 254), outside(diff, 256 - 124, 256 + 125)})});
    }
    // Predicates P0..P6 as bits of a register byte.
    static constexpr u32 kFlagBits[4] = {kFlagZero, kFlagSign, kFlagCarry, kFlagOverflow};
    bool P2r() {
        const u32 at = 8 * insn_.Bits(41, 2);
        u32 bits = ImmU(0);
        const bool cc = insn_.Bit(40); // .CC: zero, sign, carry, overflow
        for (u32 k = 0; k < (cc ? 4u : 7u); ++k) bits = U(Opcode::Or, {bits, Sel(Pred(cc ? kFlagBits[k] : k), ImmU(1u << k), ImmU(0))});
        const u32 mask = U(Opcode::And, {SrcB(false), ImmU(0xFF)});
        SetReg(insn_.rd, U(Opcode::Or, {U(Opcode::And, {Reg(insn_.ra), U(Opcode::Not, {U(Opcode::Shl, {mask, ImmU(at)})})}), U(Opcode::Shl, {U(Opcode::And, {bits, mask}), ImmU(at)})}));
        return true;
    }
    bool R2p() {
        const u32 v = U(Opcode::ShrU, {Reg(insn_.ra), ImmU(8 * insn_.Bits(41, 2))}), mask = SrcB(false);
        const bool cc = insn_.Bit(40);
        for (u32 k = 0; k < (cc ? 4u : 7u); ++k) {
            const u32 on = Cmp(I_Ne, U(Opcode::And, {mask, ImmU(1u << k)}), ImmU(0));
            const u32 bit = Cmp(I_Ne, U(Opcode::And, {v, ImmU(1u << k)}), ImmU(0));
            const u32 to = cc ? kFlagBits[k] : k;
            SetPred(to, Emit(Opcode::Select, Type::U1, {on, bit, Pred(to)}));
        }
        return true;
    }
    bool Pset() {
        const u32 op = insn_.Bits(24, 2), bop = insn_.Bits(45, 2);
        if (op == 3 || bop == 3) return Unsupported("combining operation 3");
        const u32 v = Logic(bop, Logic(op, Pred(insn_.Bits(12, 3), insn_.Bit(15)), Pred(insn_.Bits(29, 3), insn_.Bit(32))), Pred(insn_.Bits(39, 3), insn_.Bit(42)));
        SetWithFlags(Sel(v, ImmU(insn_.Bit(44) ? 0x3F800000u : 0xFFFFFFFFu), ImmU(0)));
        return true;
    }
    bool Cset(bool to_pred) {
        const u32 bop = insn_.Bits(45, 2);
        if (bop == 3) return Unsupported("combining operation 3");
        u32 t;
        if (!CcTest(insn_.Bits(8, 5), t)) return false;
        if (to_pred) { Setp(t, bop); return true; }
        const u32 v = Logic(bop, t, Pred(insn_.Bits(39, 3), insn_.Bit(42)));
        SetWithFlags(Sel(v, ImmU(insn_.Bit(44) ? 0x3F800000u : 0xFFFFFFFFu), ImmU(0)));
        return true;
    }
    bool Vote() {
        if ((insn_.raw >> 48 & 0xFFF8) == 0x50E0) { p_.notes.push_back("VOTE.VTG at " + Hex(offset_) + ": left out (a hint to the hardware)"); return true; }
        const u32 mode = insn_.Bits(48, 2);
        if (mode == 3) return Unsupported("mode 3");
        if (insn_.rd != 255) SetReg(insn_.rd, Emit(Opcode::Ballot, Type::U32, {Pred(insn_.Bits(39, 3), insn_.Bit(42))}));
        SetPred(insn_.Bits(45, 3), Emit(Opcode::Vote, Type::U1, {Pred(insn_.Bits(39, 3), insn_.Bit(42))}, mode));
        return true;
    }
    bool Membar() {
        // (with a predicate that is false it does nothing; here it is always carried out, which only orders more)
        const u32 scope = insn_.Bits(8, 2); // CTA, GL, SYS, VC
        Emit(Opcode::MemoryBarrier, Type::Void, {}, scope == 0 ? 0 : 1);
        return true;
    }
    bool Iscadd() {
        if (const bool po = insn_.Bit(48) && insn_.Bit(49); po || insn_.Bit(47)) {
            const u32 n = ImmU(insn_.Bits(39, 5)), v = Reg(insn_.ra);
            return AddInteger(U(Opcode::Shl, {insn_.Bit(49) && !po ? U(Opcode::INeg, {v}) : v, n}), SrcB(false), false, insn_.Bit(48) && !po, po, insn_.Bit(47), false, false);
        }
        u32 a = Reg(insn_.ra), b = SrcB(false);
        if (insn_.Bit(49)) a = U(Opcode::INeg, {a});
        if (insn_.Bit(48)) b = U(Opcode::INeg, {b});
        SetReg(insn_.rd, U(Opcode::IAdd, {U(Opcode::Shl, {a, ImmU(insn_.Bits(39, 5))}), b}));
        return true;
    }
    bool Imnmx() {
        if (!RejectBit(47, "condition-code write")) return false;
        if (insn_.Bits(43, 2)) return Unsupported("extended IMNMX (.XLO/.XMED/.XHI)");
        const u32 a = Reg(insn_.ra), b = SrcB(false);
        const u32 lt = Cmp(I_Lt | (insn_.Bit(48) ? kIcmpSigned : 0u), a, b);
        const u32 mn = Sel(lt, a, b), mx = Sel(lt, b, a);
        SetReg(insn_.rd, Sel(Pred(insn_.Bits(39, 3), insn_.Bit(42)), mn, mx)); // predicate true: minimum
        return true;
    }
    // BFE: bits pos.. of a, pos = b[7:0], len = b[15:8]; signed: filled with the field's top bit
    // (PTX bfe semantics; len 0 gives 0)
    bool Bfe() {
        const u32 a = insn_.Bit(40) ? Reversed(Reg(insn_.ra)) : Reg(insn_.ra), b = SrcB(false);
        const u32 pos = U(Opcode::And, {b, ImmU(0xFF)}), len = U(Opcode::And, {U(Opcode::ShrU, {b, ImmU(8)}), ImmU(0xFF)});
        u32 r = U(Opcode::And, {U(Opcode::ShrU, {a, pos}), LowMask(len)});
        if (insn_.Bit(48)) {
            // top bit of the field: a[min(pos + len - 1, 31)]; bits from min(len, 32 - pos) up copy it
            const u32 top = U(Opcode::IAdd, {U(Opcode::IAdd, {pos, len}), ImmU(0xFFFFFFFF)});
            const u32 m = Sel(Cmp(I_Gt, top, ImmU(31)), ImmU(31), top);
            const u32 sign = U(Opcode::And, {U(Opcode::ShrU, {a, m}), ImmU(1)});
            const u32 room = Sel(Cmp(I_Ge, pos, ImmU(32)), ImmU(0), U(Opcode::IAdd, {ImmU(32), U(Opcode::INeg, {pos})}));
            const u32 eff = Sel(Cmp(I_Lt, len, room), len, room);
            const u32 fill = U(Opcode::Not, {LowMask(eff)});
            r = Sel(Cmp(I_Ne, sign, ImmU(0)), U(Opcode::Or, {r, fill}), r);
            r = Sel(Cmp(I_Eq, len, ImmU(0)), ImmU(0), r);
        }
        SetWithFlags(r);
        return true;
    }
    // BFI: a inserted into c at pos = b[7:0], len = b[15:8] (PTX bfi semantics)
    bool Bfi() {
        u32 b, c;
        if (insn_.form == Form::RegCbuf) { b = Reg(insn_.rb); c = Cbuf(insn_.cbuf_index, insn_.cbuf_offset); }
        else { b = SrcB(false); c = Reg(insn_.rc); }
        const u32 a = Reg(insn_.ra);
        const u32 pos = U(Opcode::And, {b, ImmU(0xFF)}), len = U(Opcode::And, {U(Opcode::ShrU, {b, ImmU(8)}), ImmU(0xFF)});
        const u32 mask = U(Opcode::Shl, {LowMask(len), pos});
        SetWithFlags(U(Opcode::Or, {U(Opcode::And, {c, U(Opcode::Not, {mask})}), U(Opcode::And, {U(Opcode::Shl, {a, pos}), mask})}));
        return true;
    }
    bool Popc() {
        u32 b = SrcB(false);
        if (insn_.Bit(40)) b = U(Opcode::Not, {b});
        SetReg(insn_.rd, U(Opcode::Popc, {b}));
        return true;
    }
    bool Flo() {
        if (!RejectBit(47, "condition-code write")) return false;
        u32 b = SrcB(false);
        if (insn_.Bit(40)) b = U(Opcode::Not, {b});
        u32 r = U(Opcode::FindMsb, {b}, insn_.Bit(48));
        if (insn_.Bit(41)) r = Sel(Cmp(I_Eq, r, ImmU(0xFFFFFFFF)), r, U(Opcode::IAdd, {ImmU(31), U(Opcode::INeg, {r})})); // .SH: as a shift
        SetReg(insn_.rd, r);
        return true;
    }
    // The integer operand of I2F/I2I: size (0 8-bit, 1 16-bit, 2 32-bit), signed, byte/half select.
    bool IntSource(u32 size, bool sign, u32& v) {
        if (size == 3) return Unsupported("64-bit integer operand");
        const u32 sel = insn_.Bits(41, 2);
        v = SrcB(false);
        if (size == 2) return sel == 0 ? true : Unsupported("byte select on a 32-bit operand");
        if (size == 1 && sel % 2) return Unsupported("16-bit operand at an odd byte");
        const u32 bits = size == 0 ? 8 : 16;
        v = U(Opcode::Shl, {v, ImmU(32 - bits - 8 * sel)});
        v = U(sign ? Opcode::ShrS : Opcode::ShrU, {v, ImmU(32 - bits)});
        return true;
    }
    Pair Negated(Pair v) {
        const u32 lo = U(Opcode::INeg, {v.lo});
        return {lo, U(Opcode::IAdd, {U(Opcode::Not, {v.hi}), Sel(Cmp(I_Eq, v.lo, ImmU(0)), ImmU(1), ImmU(0))})};
    }
    Pair SelPair(u32 c, Pair a, Pair b) { return {Sel(c, a.lo, b.lo), Sel(c, a.hi, b.hi)}; }
    bool I2f() {
        if (!RejectBit(47, "condition-code write") || !RoundingDefault(39)) return false;
        const bool sign = insn_.Bit(13);
        const u32 to = insn_.Bits(8, 2); // 1 half, 2 single, 3 double
        if (to == 0) return Unsupported("I2F to a float of size 0");
        if (insn_.Bits(10, 2) == 3) { // from 64 bits
            if (insn_.Bits(41, 2)) return Unsupported("byte select on a 64-bit operand");
            Pair w = SrcB64(false);
            if (insn_.Bit(49) || insn_.Bit(45)) {
                if (!sign) return Unsupported("negate or absolute value of an unsigned operand");
                const u32 below = Cmp(I_Lt | kIcmpSigned, w.hi, ImmU(0));
                if (insn_.Bit(49)) w = SelPair(below, Negated(w), w);
                if (insn_.Bit(45)) w = Negated(w);
            }
            if (to == 3) SetPair(Wide2(sign ? W_S64ToF64 : W_U64ToF64, {w.lo, w.hi}));
            else {
                const u32 f = Wide1(sign ? W_S64ToF32 : W_U64ToF32, {w.lo, w.hi});
                SetReg(insn_.rd, to == 2 ? f : Emit(Opcode::F32ToHalf, Type::U32, {F(f)}));
            }
            return true;
        }
        u32 v;
        if (!IntSource(insn_.Bits(10, 2), sign, v)) return false;
        const bool negated = insn_.Bit(45) && !sign; // (of an unsigned operand: the float is)
        if (negated && to == 3) return Unsupported("the negative of an unsigned operand as a double");
        if (insn_.Bit(49) && sign) v = Sel(Cmp(I_Lt | kIcmpSigned, v, ImmU(0)), U(Opcode::INeg, {v}), v);
        if (insn_.Bit(45) && sign) v = U(Opcode::INeg, {v});
        if (to == 3) { SetPair(Wide2(sign ? W_S32ToF64 : W_U32ToF64, {v})); return true; }
        u32 f = Emit(sign ? Opcode::CvtSToF : Opcode::CvtUToF, Type::F32, {v});
        if (negated) f = Emit(Opcode::FNeg, Type::F32, {f});
        SetReg(insn_.rd, to == 2 ? f : Emit(Opcode::F32ToHalf, Type::U32, {f}));
        return true;
    }
    // Clamps a 32-bit integer (signed or not) to the range of a narrower integer type.
    u32 Clamp(u32 v, bool src_signed, u32 size, bool dst_signed) {
        if (size == 2) {
            if (src_signed == dst_signed) return v;
            // u32 -> s32: at most 0x7FFFFFFF; s32 -> u32: at least 0
            return src_signed ? Sel(Cmp(I_Lt | kIcmpSigned, v, ImmU(0)), ImmU(0), v) : Sel(Cmp(I_Gt, v, ImmU(0x7FFFFFFF)), ImmU(0x7FFFFFFF), v);
        }
        const u32 bits = size == 0 ? 8 : 16;
        const u32 hi = dst_signed ? (1u << (bits - 1)) - 1 : (1u << bits) - 1;
        const u32 lo = dst_signed ? static_cast<u32>(-(1 << (bits - 1))) : 0;
        const u32 cs = src_signed ? kIcmpSigned : 0u;
        v = Sel(Cmp(I_Gt | cs, v, ImmU(hi)), ImmU(hi), v);
        if (src_signed) v = Sel(Cmp(I_Lt | kIcmpSigned, v, ImmU(lo)), ImmU(lo), v);
        return v;
    }
    u32 HalfOperand() { return Emit(Opcode::HalfToF32, Type::F32, {U(SrcB(false))}, insn_.Bit(41)); } // .H1: the high half
    bool F2i() {
        if (!RejectBit(47, "condition-code write")) return false;
        const u32 from = insn_.Bits(10, 2), size = insn_.Bits(8, 2); // 1 half, 2 single, 3 double; 0..3: 8 to 64 bits
        const bool sign = insn_.Bit(12);
        if (from == 0) return Unsupported("F2I from a float of size 0");
        if (from == 3 || size == 3) { // by way of a double, which holds the others exactly
            if (from != 3) Ftz(44);
            Pair d;
            if (from == 3) d = DMod(SrcB64(true), insn_.Bit(49), insn_.Bit(45));
            else d = Wide2(W_F32ToF64, {U(FMod(from == 2 ? SrcB(true) : HalfOperand(), insn_.Bit(49), insn_.Bit(45)))});
            const Pair t = Wide2(W_FRound0 + insn_.Bits(39, 2), {d.lo, d.hi});
            // a NaN gives 0, but the lowest integer when exactly one of the two is 64 bits (as the Lichii compiler has it)
            const u32 nan = Emit(Opcode::WideCmp, Type::U1, {d.lo, d.hi, d.lo, d.hi}, F_Nan);
            if (size == 3) {
                Pair w = Wide2(sign ? W_F64ToS64 : W_F64ToU64, {t.lo, t.hi});
                if (from != 3) w = SelPair(nan, {ImmU(0), ImmU(0x80000000)}, w);
                SetPair(w);
            } else {
                const u32 w = Clamp(Wide1(sign ? W_F64ToS32 : W_F64ToU32, {t.lo, t.hi}), sign, size, sign);
                SetReg(insn_.rd, size == 2 ? Sel(nan, ImmU(0x80000000), w) : w);
            }
            return true;
        }
        Ftz(44);
        u32 x = FMod(from == 2 ? SrcB(true) : HalfOperand(), insn_.Bit(49), insn_.Bit(45));
        static const u32 round_mode[4] = {0, 1, 2, 3}; // round (to nearest even), floor, ceil, trunc
        x = Emit(Opcode::FRound, Type::F32, {x}, round_mode[insn_.Bits(39, 2)]);
        u32 v = U(sign ? Opcode::CvtFToS : Opcode::CvtFToU, {x});
        SetReg(insn_.rd, Clamp(v, sign, size, sign));
        return true;
    }
    bool I2i() {
        const u32 dsize = insn_.Bits(8, 2), ssize = insn_.Bits(10, 2);
        const bool dsign = insn_.Bit(12), ssign = insn_.Bit(13), sat = insn_.Bit(50);
        if (dsize == 3) return Unsupported("I2I to a 64-bit integer");
        u32 v;
        if (!IntSource(ssize, ssign, v)) return false;
        if (insn_.Bit(49)) v = Sel(Cmp(I_Lt | kIcmpSigned, v, ImmU(0)), U(Opcode::INeg, {v}), v);
        if (insn_.Bit(45)) v = U(Opcode::INeg, {v});
        if (sat) v = Clamp(v, ssign, dsize, dsign);
        else if (dsize != 2) { // the low bits, extended as the result's type is signed or not
            const u32 up = dsize == 0 ? 24 : 16;
            v = U(dsign ? Opcode::ShrS : Opcode::ShrU, {U(Opcode::Shl, {v, ImmU(up)}), ImmU(up)});
        }
        SetWithFlags(v);
        return true;
    }
    bool F2f() {
        if (!RejectBit(47, "condition-code write")) return false;
        const u32 dst = insn_.Bits(8, 2), src = insn_.Bits(10, 2); // 1 f16, 2 f32, 3 f64
        if (dst == 0 || src == 0) return Unsupported("F2F of a float of size 0");
        if (dst == 3 || src == 3) { // doubles
            if (dst == 3 && src == 3) {
                Pair d = DMod(SrcB64(true), insn_.Bit(49), insn_.Bit(45));
                if (insn_.Bit(42)) d = Wide2(W_FRound0 + insn_.Bits(39, 2), {d.lo, d.hi});
                SetPair(d);
            } else if (dst == 3) {
                Ftz(44);
                SetPair(Wide2(W_F32ToF64, {U(FMod(src == 2 ? SrcB(true) : HalfOperand(), insn_.Bit(49), insn_.Bit(45)))}));
            } else {
                if (insn_.Bits(39, 2)) p_.notes.push_back("F2F at " + Hex(offset_) + ": a directed rounding done as round to nearest");
                const Pair d = DMod(SrcB64(true), insn_.Bit(49), insn_.Bit(45));
                const u32 x = Sat(F(Wide1(W_F64ToF32, {d.lo, d.hi})), insn_.Bit(50));
                SetReg(insn_.rd, dst == 2 ? x : Emit(Opcode::F32ToHalf, Type::U32, {x}));
            }
            return true;
        }
        if (dst == 1 && src == 1) { // half to half
            u32 x = FMod(HalfOperand(), insn_.Bit(49), insn_.Bit(45));
            if (insn_.Bit(42)) x = Emit(Opcode::FRound, Type::F32, {x}, insn_.Bits(39, 2));
            SetReg(insn_.rd, Emit(Opcode::F32ToHalf, Type::U32, {Sat(x, insn_.Bit(50))}));
            return true;
        }
        if (dst == 2 && src == 1) { // half to single: exact; .H1 (bit 41) takes the high half
            const u32 x = FMod(Emit(Opcode::HalfToF32, Type::F32, {U(SrcB(false))}, insn_.Bit(41)), insn_.Bit(49), insn_.Bit(45));
            SetReg(insn_.rd, Sat(x, insn_.Bit(50)));
            return true;
        }
        if (dst == 1 && src == 2) { // single to half, nearest even, into bits 15:0 (bits 31:16 zero: assumed)
            if (insn_.Bits(39, 2)) p_.notes.push_back("F2F at " + Hex(offset_) + ": a directed rounding done as round to nearest");
            Ftz(44);
            const u32 x = Sat(FMod(SrcB(true), insn_.Bit(49), insn_.Bit(45)), insn_.Bit(50));
            SetReg(insn_.rd, Emit(Opcode::F32ToHalf, Type::U32, {x}));
            return true;
        }
        Ftz(44);
        u32 x = FMod(SrcB(true), insn_.Bit(49), insn_.Bit(45));
        const u32 r = insn_.Bits(39, 2);
        if (insn_.Bit(42)) x = Emit(Opcode::FRound, Type::F32, {x}, r); // ROUND, FLOOR, CEIL, TRUNC
        SetReg(insn_.rd, Sat(x, insn_.Bit(50)));
        return true;
    }
    bool Fset() {
        const u32 bop = insn_.Bits(45, 2);
        if (bop == 3) return Unsupported("combining operation 3");
        Ftz(55);
        const u32 a = FMod(Reg(insn_.ra), insn_.Bit(54), insn_.Bit(43));
        const u32 b = FMod(SrcB(true), insn_.Bit(44), insn_.Bit(53));
        const u32 r = Logic(bop, Emit(Opcode::FCmp, Type::U1, {a, b}, insn_.Bits(48, 4)), Pred(insn_.Bits(39, 3), insn_.Bit(42)));
        SetWithFlags(Sel(r, ImmU(insn_.Bit(52) ? 0x3F800000u : 0xFFFFFFFFu), ImmU(0))); // .BF: 1.0
        return true;
    }
    bool Iset() {
        const u32 bop = insn_.Bits(45, 2);
        if (bop == 3) return Unsupported("combining operation 3");
        const u32 cond = insn_.Bits(49, 3) | (insn_.Bit(48) ? kIcmpSigned : 0u);
        const u32 ra = Reg(insn_.ra), rb = SrcB(false);
        const u32 r = Logic(bop, insn_.Bit(43) ? CompareExtended(cond, ra, rb) : Cmp(cond, ra, rb), Pred(insn_.Bits(39, 3), insn_.Bit(42)));
        SetWithFlags(Sel(r, ImmU(insn_.Bit(44) ? 0x3F800000u : 0xFFFFFFFFu), ImmU(0)));
        return true;
    }
    bool Psetp() {
        const u32 op = insn_.Bits(24, 2), bop = insn_.Bits(45, 2);
        if (op == 3 || bop == 3) return Unsupported("combining operation 3");
        const u32 a = Pred(insn_.Bits(12, 3), insn_.Bit(15)), b = Pred(insn_.Bits(29, 3), insn_.Bit(32));
        const u32 c = Pred(insn_.Bits(39, 3), insn_.Bit(42));
        const u32 p = Logic(bop, Logic(op, a, b), c), q = Logic(bop, Logic(op, Emit(Opcode::LNot, Type::U1, {a}), b), c); // (the second result has its first operand turned round, not the whole)
        SetPred(insn_.Bits(3, 3), p);
        SetPred(insn_.Bits(0, 3), q);
        return true;
    }

    // IMAD32I: a times the immediate, plus the destination register.
    bool Imad32i() {
        if (!RejectBit(52, "condition-code write")) return false;
        u32 a = Reg(insn_.ra), c = Reg(insn_.rd);
        if (insn_.Bit(56)) a = U(Opcode::INeg, {a});
        if (insn_.Bit(55)) c = U(Opcode::INeg, {c});
        return Multiply(a, ImmU(insn_.imm), insn_.Bit(54), insn_.Bit(57), insn_.Bit(53), c);
    }
    // IMADSP: a multiply-add on parts of its operands (24 or 16 bits), the low 32 bits.
    bool Imadsp() {
        if (!RejectBit(47, "condition-code write")) return false;
        const bool rc = insn_.form == Form::RegCbuf;
        const u32 b = rc ? Reg(insn_.Bits(39, 8)) : SrcB(false), c = rc ? Cbuf(insn_.cbuf_index, insn_.cbuf_offset) : Reg(insn_.Bits(39, 8));
        // 0 the whole word, 1 its low 24 bits, 2 the low half, 3 the high half; signed or not (envydis's tables)
        auto part = [&](u32 v, u32 what, bool sign) {
            if (what == 0) return v;
            if (what == 3) return U(sign ? Opcode::ShrS : Opcode::ShrU, {v, ImmU(16)});
            const u32 up = ImmU(what == 1 ? 8 : 16);
            return U(sign ? Opcode::ShrS : Opcode::ShrU, {U(Opcode::Shl, {v, up}), up});
        };
        const u32 pa = part(Reg(insn_.ra), insn_.Bits(49, 2), insn_.Bit(48)), pb = part(b, insn_.Bit(54) ? 2 : 1, insn_.Bit(53));
        if (insn_.Bits(51, 2) == 3) return Unsupported("addend part 3");
        SetReg(insn_.rd, U(Opcode::IAdd, {U(Opcode::IMul, {pa, pb}), part(c, insn_.Bits(51, 2), insn_.Bit(48))}));
        return true;
    }

    // ---- attributes and constant buffers -------------------------------------------------------
    ShaderType Stage() const { return hdr_ ? hdr_->shader_type : ShaderType::Invalid; }
    static bool Generic(u32 a) { return Varying(a); } // (OpenGL's fixed ones too)
    u32 Input(u32 addr, u32 mode, Type t) {
        auto [it, fresh] = p_.inputs.emplace(addr, mode);
        if (!fresh && (it->second ^ mode) == InCentroid) it->second &= ~static_cast<u32>(InCentroid); // both places: each read names its own
        else if (!fresh && it->second != mode) { Unsupported("attribute " + Hex(addr) + " read with two interpolation modes"); }
        return Emit(Opcode::GetInput, t, {}, addr, mode);
    }
    bool Tess() const { return Stage() == ShaderType::TessellationInit || Stage() == ShaderType::Tessellation; }
    bool AttributeCommon(bool store) {
        if (insn_.Bit(31) && !Tess()) return Unsupported("patch attributes outside tessellation");
        if (!store && insn_.Bit(32) && !Tess()) return Unsupported("reading output attributes");
        if (insn_.Bits(39, 8) != 255 && Stage() != ShaderType::Geometry && !Tess())
            return Unsupported("vertex-select register in a vertex shader"); // (no operand form: read the field)
        if (insn_.Bits(20, 10) % 4) return Unsupported("unaligned attribute address");
        return true;
    }
    // Geometry inputs of one vertex of the primitive: ALD with the vertex register (bits 39..46)
    // holding the vertex's handle, which ISBERD made from the vertex index (NEXUS models the handle
    // as the index itself; programs only pass it to ALD). RZ is handle (vertex) 0: compilers fold a
    // zero index into RZ (UAM's tess.tesc writes gl_out[0] that way).
    u32 VertexInput(u32 addr, u32 vreg) {
        auto [it, fresh] = p_.inputs.emplace(addr, InRaw);
        (void)it; (void)fresh;
        p_.per_vertex_inputs = true;
        return Emit(Opcode::GetInput, Type::U32, {Reg(vreg)}, addr, InRaw);
    }
    // ---- indexed attributes. AL2P turns a register plus an offset into the address ALD, AST and IPA.IDX
    // use; NEXUS keeps the address as it is (programs only pass it on). An access is a choice between the
    // attributes that the header declares: the one at the address, or 0 when there is none.
    bool Al2p() {
        if (insn_.Bits(44, 3) != 7) return Unsupported("AL2P writing a predicate");
        const u32 off = static_cast<u32>(static_cast<i32>(insn_.Bits(20, 11) << 21) >> 21);
        const u32 n = insn_.Bits(47, 2) + 1, a = U(Opcode::IAdd, {RegAt(insn_.ra, 0), ImmU(off)});
        for (u32 k = 0; k < n; ++k) SetReg(insn_.rd == 255 ? 255 : insn_.rd + k, k ? U(Opcode::IAdd, {a, ImmU(4 * k)}) : a);
        return true;
    }
    std::vector<u32> DeclaredGenerics(const std::array<u8, 32>& masks) const {
        std::vector<u32> v;
        for (u32 s = 0; s < 32; ++s) for (u32 c = 0; c < 4; ++c) if (masks[s] >> c & 1) v.push_back(0x80 + 16 * s + 4 * c);
        return v;
    }
    template <typename Load> u32 IndexedLoad(const std::vector<u32>& from, u32 addr, Load load) {
        const u32 a = U(Opcode::And, {addr, ImmU(~3u)});
        u32 v = ImmU(0);
        for (u32 at : from) v = Emit(Opcode::Select, Type::U32, {Emit(Opcode::ICmp, Type::U1, {a, ImmU(at)}, I_Eq), U(load(at)), v});
        return v;
    }
    bool AldIndexed() {
        const ShaderType st = Stage();
        if (insn_.Bits(31, 2)) return Unsupported("indexed access to patch or output attributes");
        const u32 n = insn_.Bits(47, 2) + 1, vreg = insn_.Bits(39, 8), base = U(Opcode::IAdd, {Reg(insn_.ra), ImmU(insn_.Bits(20, 10))});
        std::vector<u32> from = DeclaredGenerics(hdr_->input_generic);
        if (st != ShaderType::Vertex) for (u32 c = 0; c < 4; ++c) if (hdr_->input_system_b >> (4 + c) & 1) from.push_back(0x70 + 4 * c);
        std::vector<u32> vals;
        for (u32 k = 0; k < n; ++k)
            vals.push_back(IndexedLoad(from, k ? U(Opcode::IAdd, {base, ImmU(4 * k)}) : base, [&](u32 a) { return st == ShaderType::Vertex ? Input(a, InRaw, Type::U32) : VertexInput(a, vreg); }));
        for (u32 k = 0; k < n; ++k) SetReg(insn_.rd == 255 || insn_.rd + k > 254 ? 255 : insn_.rd + k, vals[k]);
        return true;
    }
    bool AstIndexed() {
        if (insn_.Bit(31)) return Unsupported("indexed access to patch attributes");
        const bool control = Stage() == ShaderType::TessellationInit;
        const u32 n = insn_.Bits(47, 2) + 1, base = U(Opcode::IAdd, {Reg(insn_.ra), ImmU(insn_.Bits(20, 10))});
        std::vector<u32> vals;
        for (u32 k = 0; k < n; ++k) vals.push_back(insn_.rd == 255 ? ImmU(0) : RegAt(insn_.rd, k));
        const u32 vertex = control ? Reg(insn_.Bits(39, 8)) : 0;
        std::vector<u32> to = DeclaredGenerics(hdr_->output_generic);
        for (u32 c = 0; c < 4; ++c) if (hdr_->output_system_b >> (4 + c) & 1) to.push_back(0x70 + 4 * c); // the position
        if (!control) for (u32 c = 0; c < 8; ++c) if (hdr_->output_system_c >> c & 1) to.push_back(0x2C0 + 4 * c); // clip distances
        for (u32 at : to) {
            p_.outputs.insert(at);
            if (control) p_.per_vertex_outputs = true;
            for (u32 k = 0; k < n; ++k) {
                u32 hit = Emit(Opcode::ICmp, Type::U1, {U(Opcode::And, {base, ImmU(~3u)}), ImmU(at - 4 * k)}, I_Eq);
                if (guard_) hit = Emit(Opcode::LAnd, Type::U1, {hit, *guard_});
                Within(Opcode::SetOutput, Type::Void, control ? std::vector<u32>{vals[k], vertex} : std::vector<u32>{vals[k]}, hit, at);
            }
        }
        return true;
    }
    bool Ald() {
        const ShaderType st = Stage();
        if (insn_.ra != 255 && (st == ShaderType::Vertex || st == ShaderType::Geometry || Tess())) return AldIndexed();
        if (st == ShaderType::TessellationInit || st == ShaderType::Tessellation) return AldTess();
        if (st != ShaderType::Vertex && st != ShaderType::Geometry) return Unsupported("ALD outside a vertex, geometry or tessellation shader");
        if (!AttributeCommon(false)) return false;
        const u32 n = insn_.Bits(47, 2) + 1, base = insn_.Bits(20, 10), vreg = insn_.Bits(39, 8);
        std::vector<u32> vals;
        for (u32 k = 0; k < n; ++k) {
            const u32 a = base + 4 * k;
            if (st == ShaderType::Vertex) {
                if (!GenericAttribute(a) && a != 0x2F8 && a != 0x2FC) return Unsupported("vertex input attribute " + Hex(a));
                vals.push_back(Input(a, InRaw, Type::U32));
            } else if (a == 0x60) {
                vals.push_back(Input(a, InRaw, Type::U32)); // primitive id (one per primitive)
            } else if (Generic(a) || (a >= 0x70 && a < 0x80)) {
                vals.push_back(VertexInput(a, vreg));
            } else {
                return Unsupported("geometry input attribute " + Hex(a));
            }
        }
        for (u32 k = 0; k < n; ++k)
            if (insn_.rd != 255) SetReg(insn_.rd + k <= 254 ? insn_.rd + k : 255, vals[k]);
        return true;
    }
    // Which output vertex a control shader means: the register's, or without one (RZ) the thread's own, as nouveau
    // compiles gl_out[gl_InvocationID].
    u32 ControlVertex(u32 vreg) {
        if (vreg != 255) return Reg(vreg);
        p_.specials.insert(0x11);
        return Emit(Opcode::GetSpecial, Type::U32, {}, 0x11);
    }
    // Tessellation loads. Control shaders: per-vertex inputs of the input patch (vertex register: an
    // ISBERD handle), their own per-vertex outputs read back (.O; vertex register: the output vertex
    // index) and patch outputs read back (.P.O). Evaluation shaders: per-vertex inputs (ISBERD
    // handle), patch inputs (.P), the tessellation coordinate (.O a[0x2F0], a[0x2F4], whose vertex
    // register holds the lane id: nouveau's pattern). Both: primitive id.
    bool AldTess() {
        if (!AttributeCommon(false)) return false;
        const bool tcs = Stage() == ShaderType::TessellationInit;
        const bool patch = insn_.Bit(31), out = insn_.Bit(32);
        const u32 n = insn_.Bits(47, 2) + 1, base = insn_.Bits(20, 10), vreg = insn_.Bits(39, 8);
        std::vector<u32> vals;
        for (u32 k = 0; k < n; ++k) {
            const u32 a = base + 4 * k;
            if (patch) {
                if (tcs && !out) return Unsupported("patch inputs in a tessellation control shader");
                if (!tcs && out) return Unsupported("patch outputs read in a tessellation evaluation shader");
                if (a >= 0x220) return Unsupported("patch attribute " + Hex(a));
                if (out) p_.outputs.insert(a | kPatchKey); // control: its own patch output read back
                else p_.inputs.emplace(a | kPatchKey, InRaw | InPatch);
                vals.push_back(Emit(Opcode::GetInput, Type::U32, {}, a, InPatch | (out ? static_cast<u32>(InOutput) : 0u)));
            } else if (out && tcs) {
                if (!Generic(a) && !(a >= 0x70 && a < 0x80)) return Unsupported("control output " + Hex(a) + " read back");
                p_.outputs.insert(a);
                p_.per_vertex_outputs = true;
                vals.push_back(Emit(Opcode::GetInput, Type::U32, {ControlVertex(vreg)}, a, InOutput));
            } else if (out) {
                if (a != 0x2F0 && a != 0x2F4) return Unsupported("evaluation output " + Hex(a) + " read");
                if (vreg == 255 || !laneid_.count(vreg)) return Unsupported("tessellation coordinate without the lane id as its vertex");
                vals.push_back(Input(a, InRaw, Type::U32));
            } else if (a == 0x60) {
                vals.push_back(Input(a, InRaw, Type::U32));
            } else if (Generic(a) || (a >= 0x70 && a < 0x80)) {
                vals.push_back(VertexInput(a, vreg));
            } else {
                return Unsupported("tessellation input attribute " + Hex(a));
            }
        }
        for (u32 k = 0; k < n; ++k)
            if (insn_.rd != 255) SetReg(insn_.rd + k <= 254 ? insn_.rd + k : 255, vals[k]);
        return true;
    }
    // Tessellation control stores: per-vertex outputs (vertex register: the output vertex index)
    // and patch outputs (.P: tessellation levels at 0x000..0x014, patch attributes from 0x020).
    bool AstTcs() {
        if (!AttributeCommon(true)) return false;
        const bool patch = insn_.Bit(31);
        const u32 n = insn_.Bits(47, 2) + 1, base = insn_.Bits(20, 10), vreg = insn_.Bits(39, 8);
        for (u32 k = 0; k < n; ++k) {
            const u32 a = base + 4 * k;
            if (patch ? (a >= 0x220 || (a >= 0x018 && a < 0x020)) : (!Generic(a) && !(a >= 0x70 && a < 0x80)))
                return Unsupported(std::string(patch ? "patch" : "control") + " output attribute " + Hex(a));
        }
        for (u32 k = 0; k < n; ++k) {
            const u32 a = base + 4 * k, r = insn_.rd == 255 ? 255 : insn_.rd + k;
            const u32 v = Reg(r <= 254 ? r : 255);
            if (patch) {
                p_.outputs.insert(a | kPatchKey);
                Effect(Opcode::SetOutput, Type::Void, {v}, a, InPatch);
            } else {
                p_.outputs.insert(a);
                p_.per_vertex_outputs = true;
                Effect(Opcode::SetOutput, Type::Void, {v, ControlVertex(vreg)}, a);
            }
        }
        return true;
    }
    bool Ast() {
        const ShaderType st = Stage();
        if (insn_.ra != 255 && (st == ShaderType::Vertex || st == ShaderType::Geometry || Tess())) return AstIndexed();
        if (st == ShaderType::TessellationInit) return AstTcs();
        if (st != ShaderType::Vertex && st != ShaderType::Geometry && st != ShaderType::Tessellation)
            return Unsupported("AST outside a vertex, geometry or tessellation shader");
        if (st == ShaderType::Tessellation && (insn_.Bit(31) || insn_.Bits(39, 8) != 255)) return Unsupported("patch or per-vertex store in an evaluation shader");
        if (!AttributeCommon(true)) return false;
        // geometry: the vertex register holds the handle of the vertex being built (from OUT); the
        // store goes to the current vertex's outputs
        const u32 n = insn_.Bits(47, 2) + 1, base = insn_.Bits(20, 10);
        for (u32 k = 0; k < n; ++k) {
            const u32 a = base + 4 * k;
            const bool layer = a == 0x64 || a == 0x68;
            if (!Generic(a) && !(a >= 0x6C && a < 0x80) && !(a >= 0x2C0 && a < 0x2E0) && !layer)
                return Unsupported("output attribute " + Hex(a));
        }
        for (u32 k = 0; k < n; ++k) {
            const u32 r = insn_.rd == 255 ? 255 : insn_.rd + k;
            p_.outputs.insert(base + 4 * k);
            Effect(Opcode::SetOutput, Type::Void, {Reg(r <= 254 ? r : 255)}, base + 4 * k);
        }
        return true;
    }
    // The value of a pixel input as IPA delivers it, at the pixel's centre, a covered place (centroid) or an
    // offset from the centre: 16-bit x and y in 1/4096 of a pixel (nouveau's INTERP_OFFSET).
    std::optional<u32> PixelInput(u32 addr, u32 mode, u32 sample, u32 offset) {
        const u32 centroid = sample == 1 ? static_cast<u32>(InCentroid) : 0u;
        auto at_offset = [&](u32 v, u32 m) { // the same input again, interpolated at the offset
            if (sample != 2) return v;
            p_.insts[v].aux = m | InOffset;
            p_.insts[v].args[p_.insts[v].nargs++] = offset;
            return v;
        };
        if (addr == 0x3FC) { // front face: all ones when front-facing, zero otherwise (nouveau: -(face | 1) is +1.0 for front)
            if (mode == 1) { Unsupported("IPA.MULTIPLY of the front-face flag"); return std::nullopt; }
            return Input(addr, InRaw, Type::U32);
        }
        if (addr == 0x60 || addr == 0x64 || addr == 0x68) { // primitive id, layer, viewport index: integers
            if (mode == 1) { Unsupported("IPA.MULTIPLY of the primitive id, layer or viewport index"); return std::nullopt; }
            return Input(addr, InRaw, Type::U32);
        }
        if (addr == 0x2E0 || addr == 0x2E4) return Input(addr, InScreenLinear, Type::F32); // the coordinate within a point (UAM: gl_PointCoord)
        if (addr >= 0x70 && addr < 0x80 && addr % 4 == 0) {
            const u32 v = Input(addr, InFragCoord, Type::F32);
            if (sample != 2) return v;
            return FragCoordAt(v, offset);
        }
        if (Generic(addr) && addr % 4 == 0) {
            const u32 slot = (addr - 0x80) / 16, comp = (addr % 16) / 4;
            PixelImap m = hdr_->pixel_input_mode[slot][comp];
            if (m == PixelImap::Unused) { // not declared: as the vector's other components, or with perspective (the Lichii compiler)
                for (PixelImap other : hdr_->pixel_input_mode[slot]) if (other != PixelImap::Unused && m == PixelImap::Unused) m = other;
                if (m == PixelImap::Unused) m = PixelImap::Perspective;
                p_.notes.push_back("IPA at " + Hex(offset_) + " of attribute " + Hex(addr) + ", which the header does not declare");
            }
            if (mode == 2 || m == PixelImap::Constant) return F(Input(addr, InRaw, Type::U32));
            if (m == PixelImap::Perspective) {
                // Maxwell interpolates attribute / w linearly in screen space (programs multiply by
                // w themselves): the perspective-correct value times FragCoord.w (= 1/w)
                const u32 pc = at_offset(Input(addr, InPerspective | centroid, Type::F32), InPerspective);
                if (mode == 3) return pc; // SC: as the state says, which is with perspective here (flat colours: the header's mode, set by the cache)
                u32 w = Input(0x7C, InFragCoord, Type::F32);
                if (sample == 2) w = FragCoordAt(w, offset);
                return Emit(Opcode::FMul, Type::F32, {pc, w});
            }
            if (m == PixelImap::ScreenLinear) return at_offset(Input(addr, InScreenLinear | centroid, Type::F32), InScreenLinear);
        }
        Unsupported("pixel input attribute " + Hex(addr));
        return std::nullopt;
    }
    // A component of the position at an offset: it changes linearly across the screen.
    u32 FragCoordAt(u32 v, u32 offset) {
        for (u32 axis = 0; axis < 2; ++axis) {
            const u32 fixed = U(Opcode::ShrS, {axis ? offset : U(Opcode::Shl, {offset, ImmU(16)}), ImmU(16)});
            const u32 o = Emit(Opcode::FMul, Type::F32, {Emit(Opcode::CvtSToF, Type::F32, {fixed}), ImmF(0x39800000u)}); // / 4096
            v = Emit(Opcode::FAdd, Type::F32, {v, Emit(Opcode::FMul, Type::F32, {Emit(Opcode::FDeriv, Type::F32, {v}, axis), o})});
        }
        return v;
    }
    bool Ipa() {
        if (Stage() != ShaderType::Pixel) return Unsupported("IPA outside a pixel shader");
        const bool indexed = insn_.Bit(38);
        const u32 mode = insn_.Bits(54, 2), sample = insn_.Bits(52, 2);
        if (sample == 3) return Unsupported("IPA sample mode 3");
        if (!indexed && (insn_.Bits(47, 3) != 7 || insn_.Bit(50))) return Unsupported("IPA with a predicate operand other than PT");
        if (indexed && sample == 2) return Unsupported("indexed IPA at an offset");
        const u32 offset = sample == 2 ? RegAt(insn_.Bits(39, 8), 0) : 0;
        u32 v;
        if (indexed) { // ra + the offset in bits 28..37: one of the declared inputs (AL2P)
            std::vector<u32> from;
            for (u32 s = 0; s < kVaryingSlots; ++s) for (u32 c = 0; c < 4; ++c) if (hdr_->pixel_input_mode[s][c] != PixelImap::Unused) from.push_back(0x80 + 16 * s + 4 * c);
            const u32 a = U(Opcode::IAdd, {RegAt(insn_.ra, 0), ImmU(insn_.Bits(28, 10))});
            v = F(IndexedLoad(from, a, [&](u32 at) { return PixelInput(at, mode, sample, offset).value_or(ImmU(0)); }));
        } else {
            const auto x = PixelInput(insn_.Bits(28, 10), mode, sample, offset);
            if (!x) return false;
            v = *x;
        }
        if (mode == 1) v = Emit(Opcode::FMul, Type::F32, {F(v), F(Reg(insn_.Bits(20, 8)))}); // multiply mode (multiplier in bits 20..27)
        SetReg(insn_.rd, insn_.Bit(51) ? Sat(F(v), true) : v);
        return true;
    }
    bool Ldc() {
        // .IL, .IS, .ISL: the register's high half is added to the buffer index, its low half to the
        // offset (nouveau's LDC_IS: (index << 16) + offset); how the three differ (which overflows go
        // where) is not documented, and offsets here do not carry into the index
        const bool indexed = insn_.Bits(44, 2) != 0 && insn_.ra != 255;
        const u32 size = insn_.Bits(48, 3);
        if (size > 5) return Unsupported("LDC size " + std::to_string(size));
        const u32 index = insn_.Bits(36, 5);
        const u32 off = static_cast<u32>(static_cast<i32>(insn_.Bits(20, 16) << 16) >> 16);
        u32 addr = ImmU(off), slot = 0;
        if (indexed) {
            const u32 v = Reg(insn_.ra);
            addr = U(Opcode::And, {U(Opcode::IAdd, {U(Opcode::And, {v, ImmU(0xFFFF)}), addr}), ImmU(0xFFFF)});
            slot = U(Opcode::ShrU, {v, ImmU(16)});
        } else if (insn_.ra != 255) {
            addr = Emit(Opcode::IAdd, Type::U32, {Reg(insn_.ra), addr});
        }
        for (u32 k = index; k < (indexed ? CbufSlots() : index + 1); ++k) p_.cbufs_used[k] = true;
        auto word = [&](u32 a) { return indexed ? Emit(Opcode::GetCbuf, Type::U32, {a, slot}, index) : Emit(Opcode::GetCbuf, Type::U32, {a}, index); };
        if (size == 4) { SetReg(insn_.rd, word(addr)); return true; }
        if (size == 5) {
            if (insn_.rd % 2 && insn_.rd != 255) return Unsupported("64-bit LDC to an odd register");
            const u32 lo = word(addr), hi = word(Emit(Opcode::IAdd, Type::U32, {addr, ImmU(4)}));
            SetReg(insn_.rd, lo);
            SetReg(insn_.rd == 255 ? 255 : insn_.rd + 1, hi);
            return true;
        }
        // 8 and 16 bits: from the aligned word, at the byte (u8/s8) or halfword (u16/s16) offset
        const bool half = size >= 2, sign = size % 2;
        const u32 w = word(addr);
        const u32 byte = Emit(Opcode::And, Type::U32, {addr, ImmU(half ? 2u : 3u)});
        const u32 sh = Emit(Opcode::Shl, Type::U32, {byte, ImmU(3)});
        const u32 up = Emit(Opcode::Shl, Type::U32, {w, Emit(Opcode::IAdd, Type::U32, {ImmU(half ? 16u : 24u), Emit(Opcode::INeg, Type::U32, {sh})})});
        const u32 v = Emit(sign ? Opcode::ShrS : Opcode::ShrU, Type::U32, {up, ImmU(half ? 16u : 24u)});
        SetReg(insn_.rd, v);
        return true;
    }


    // ---- textures -----------------------------------------------------------------------------
    // Operand and destination layouts are the hardware's (envydis gives the fields; nouveau's
    // Maxwell code generator, read in UAM's copy of it, how the registers are filled:
    // docs/stage2/SHADERS.md, "Textures").
    bool IsPixel() const { return hdr_ && hdr_->shader_type == ShaderType::Pixel; }
    u32 RegAt(u32 base, u32 k) { return base == 255 || base + k >= 255 ? ImmU(0) : Reg(base + k); }
    // The first texture use of a handle fixes its image type; a different use makes a texture of its own (kHandleKind).
    bool UseTexture(TexInfo& t) {
        if (t.kind == TexKind::QuerySize || t.handle_value != ~0u) return true; // resolved in Finish()
        TexBinding b{t.dim, t.array, t.shadow, t.ms};
        if (!t.count) for (u32 h = t.handle;; h += kHandleKindOne) {
            const auto it = p_.textures.find(h);
            if (it != p_.textures.end() && (it->second.dim != b.dim || it->second.array != b.array || it->second.shadow != b.shadow || it->second.ms != b.ms) && (h & kHandleKind) != kHandleKind) continue;
            t.handle = h;
            break;
        }
        for (u32 k = 0; k < std::max(t.count, 1u); ++k) {
            auto [it, fresh] = p_.textures.emplace(t.handle + k, b);
            if (!fresh && (it->second.dim != b.dim || it->second.array != b.array || it->second.shadow != b.shadow || it->second.ms != b.ms))
                return Unsupported("texture " + std::to_string(t.handle + k) + " used as two different image types");
        }
        return true;
    }
    // Emits the operation; args: coordinates then the optional ones in TexInfo's order.
    u32 EmitTex(TexInfo t, const std::vector<u32>& coords, std::optional<u32> layer, std::optional<u32> lod, std::optional<u32> dref,
                std::optional<u32> offset = std::nullopt, const std::vector<u32>& grads = {}, std::optional<u32> sample = std::nullopt) {
        std::vector<u32> a = coords;
        if (sample) { t.ms_arg = static_cast<i8>(a.size()); a.push_back(U(*sample)); }
        if (layer) { t.array_arg = static_cast<i8>(a.size()); a.push_back(U(Emit(Opcode::And, Type::U32, {U(*layer), ImmU(0xFFFF)}))); }
        if (lod) { t.lod_arg = static_cast<i8>(a.size()); a.push_back(*lod); }
        if (dref) { t.dref_arg = static_cast<i8>(a.size()); a.push_back(F(*dref)); }
        if (offset) {
            if (auto c = ConstValue(*offset)) { t.offset_const = true; t.offset_value = *c; }
            else { t.offset_arg = static_cast<i8>(a.size()); a.push_back(U(*offset)); }
        }
        if (t.handle_value != ~0u) t.select_arg = 0; // (its place: below)
        if (!grads.empty()) { t.grad_arg = static_cast<i8>(a.size()); for (u32 g : grads) a.push_back(F(g)); }
        if (t.select_arg >= 0) { t.select_arg = static_cast<i8>(a.size()); a.push_back(t.handle_value); } // last: dropped when the handle turns out to be one texture's
        p_.tex.push_back(t);
        Inst in;
        in.op = Opcode::Tex;
        in.type = Type::V4;
        in.imm = static_cast<u32>(p_.tex.size() - 1);
        in.guest_offset = offset_;
        for (u32 x : a) in.args[in.nargs++] = x;
        p_.insts.push_back(in);
        const u32 id = static_cast<u32>(p_.insts.size() - 1);
        block_->code.push_back(id);
        return id;
    }
    // The constant a value has, when the translator knows it: an immediate, a register set from one
    // earlier in the block (unguarded), or a shift of such a value by a constant.
    std::optional<u32> ConstValue(u32 v) const {
        const Inst& in = p_.insts[v];
        switch (in.op) {
        case Opcode::Imm: return in.imm;
        case Opcode::BitcastToU32: case Opcode::BitcastToF32: return ConstValue(in.args[0]);
        case Opcode::GetReg: { if (in.imm == 255) return 0u; const auto it = read_value_.find(v); return it == read_value_.end() ? std::nullopt : std::optional<u32>(it->second); } // (what it was then: the register may have another value by now)
        case Opcode::ShrU: case Opcode::Shl: case Opcode::And: {
            const auto a = ConstValue(in.args[0]), b = ConstValue(in.args[1]);
            if (!a || !b) return std::nullopt;
            if (in.op == Opcode::And) return *a & *b;
            if (*b >= 32) return 0u;
            return in.op == Opcode::Shl ? *a << *b : *a >> *b;
        }
        default: return std::nullopt;
        }
    }
    u32 Comp(u32 tex, u32 c) { return Emit(Opcode::TexComp, Type::U32, {tex}, c); }
    bool TexCommon(TexInfo& t, bool ndv_bit, bool half_results) {
        t.half = half_results;
        // (a bias outside a pixel shader is the level itself: the implicit level is 0 there)
        if (t.lod == TexLod::Implicit && t.kind == TexKind::Sample && !IsPixel())
            p_.notes.push_back(std::string(Name()) + " at " + Hex(offset_) + ": implicit LOD outside a pixel shader sampled at level 0");
        (void)ndv_bit;
        return UseTexture(t);
    }
    // Scalar forms (TEXS, TLDS, TLD4S): sources fill ra (and ra+1 when there are three or more),
    // then rb, rb+1. Results: the first two components to rd, rd+1, the others to the register at
    // bits 28..35 and the one after it.
    std::vector<u32> ScalarSources(u32 n) {
        const u32 ra = insn_.Bits(8, 8), rb = insn_.Bits(20, 8);
        if (n == 1) return {RegAt(ra, 0)};
        if (n == 2) return {RegAt(ra, 0), RegAt(rb, 0)};
        if (n == 3) return {RegAt(ra, 0), RegAt(ra, 1), RegAt(rb, 0)};
        return {RegAt(ra, 0), RegAt(ra, 1), RegAt(rb, 0), RegAt(rb, 1)};
    }
    // A component of a sample. With a depth comparison, which has one result: the result three times, then 1 (as the Lichii
    // compiler reads them; OpenGL's shadow2D gave such a vector).
    u32 SampleComp(u32 tex, u32 c) {
        const TexInfo& t = p_.tex[p_.insts[tex].imm];
        if (!t.shadow || t.kind != TexKind::Sample) return Comp(tex, c);
        return c < 3 ? Comp(tex, 0) : ImmF(0x3F800000u);
    }
    void ScalarResults(u32 tex, const std::vector<u32>& comps) {
        const u32 rd = insn_.Bits(0, 8), rd2 = insn_.Bits(28, 8);
        std::vector<u32> vals;
        for (u32 c : comps) vals.push_back(SampleComp(tex, c)); // all read before any register is written
        if (p_.tex[p_.insts[tex].imm].half) { // two halves in each register: the first two components in rd, the others in the second one
            for (u32& v : vals) v = Emit(Opcode::F32ToHalf, Type::U32, {F(v)});
            for (size_t k = 0; k < vals.size(); k += 2)
                SetReg(k ? rd2 : rd, k + 1 < vals.size() ? U(Opcode::Or, {vals[k], U(Opcode::Shl, {vals[k + 1], ImmU(16)})}) : vals[k]);
            return;
        }
        for (size_t k = 0; k < vals.size(); ++k) {
            const u32 base = k < 2 ? rd : rd2, r = base == 255 ? 255 : base + static_cast<u32>(k % 2);
            SetReg(r > 255 ? 255 : r, vals[k]);
        }
    }
    // Components of TEXS and TLDS (bits 50..52; the table depends on whether a second
    // destination is given).
    bool ScalarMask(std::vector<u32>& comps) {
        const u32 sel = insn_.Bits(50, 3);
        static const std::vector<u32> one_two[8] = {{0}, {1}, {2}, {3}, {0, 1}, {0, 3}, {1, 3}, {2, 3}};
        static const std::vector<u32> three_four[5] = {{0, 1, 2}, {0, 1, 3}, {0, 2, 3}, {1, 2, 3}, {0, 1, 2, 3}};
        if (insn_.Bits(28, 8) == 255) { comps = one_two[sel]; return true; }
        if (sel > 4) return Unsupported("component selection " + std::to_string(sel));
        comps = three_four[sel];
        return true;
    }
    bool Texs() {
        // bits 53..56: dimension and level mode (and depth compare)
        struct M { TexDim dim; bool array; TexLod lod; bool dc; };
        static const M modes[14] = {
            {TexDim::D1, false, TexLod::Zero, false},     {TexDim::D2, false, TexLod::Implicit, false},
            {TexDim::D2, false, TexLod::Zero, false},     {TexDim::D2, false, TexLod::Explicit, false},
            {TexDim::D2, false, TexLod::Implicit, true},  {TexDim::D2, false, TexLod::Explicit, true},
            {TexDim::D2, false, TexLod::Zero, true},      {TexDim::D2, true, TexLod::Implicit, false},
            {TexDim::D2, true, TexLod::Zero, false},      {TexDim::D2, true, TexLod::Zero, true},
            {TexDim::D3, false, TexLod::Implicit, false}, {TexDim::D3, false, TexLod::Zero, false},
            {TexDim::Cube, false, TexLod::Implicit, false}, {TexDim::Cube, false, TexLod::Explicit, false}};
        const u32 mode = insn_.Bits(53, 4);
        if (mode >= 14) return Unsupported("TEXS mode " + std::to_string(mode));
        const M m = modes[mode];
        TexInfo t;
        t.kind = TexKind::Sample; t.dim = m.dim; t.array = m.array; t.shadow = m.dc; t.lod = m.lod; t.handle = insn_.Bits(36, 13);
        std::vector<u32> comps;
        if (!ScalarMask(comps)) return false;
        if (!TexCommon(t, false, !insn_.Bit(59))) return false; // bit 59 clear: half-precision results
        // sources: [layer], coordinates, [level], [depth reference]
        const u32 nc = TexCoords(m.dim);
        const u32 n = (m.array ? 1 : 0) + nc + (m.lod == TexLod::Explicit ? 1 : 0) + (m.dc ? 1 : 0);
        const std::vector<u32> src = ScalarSources(n);
        size_t k = 0;
        std::optional<u32> layer, lod, dref;
        if (m.array) layer = src[k++];
        std::vector<u32> coords;
        for (u32 c = 0; c < nc; ++c) coords.push_back(F(src[k++]));
        if (m.lod == TexLod::Explicit) lod = F(src[k++]);
        if (m.dc) dref = src[k++];
        ScalarResults(EmitTex(t, coords, layer, lod, dref), comps);
        return true;
    }
    bool Tlds() {
        struct M { TexDim dim; bool array; bool ll; bool aoffi; bool ms; };
        const u32 mode = insn_.Bits(53, 4);
        static const std::map<u32, M> modes = {
            {0, {TexDim::D1, false, false, false, false}}, {1, {TexDim::D1, false, true, false, false}},
            {2, {TexDim::D2, false, false, false, false}}, {4, {TexDim::D2, false, false, true, false}},
            {5, {TexDim::D2, false, true, false, false}},  {6, {TexDim::D2, false, false, false, true}},
            {7, {TexDim::D3, false, false, false, false}}, {8, {TexDim::D2, true, false, false, false}},
            {12, {TexDim::D2, false, true, true, false}}};
        auto it = modes.find(mode);
        if (it == modes.end()) return Unsupported("TLDS mode " + std::to_string(mode));
        const M m = it->second;
        TexInfo t;
        t.kind = TexKind::Fetch; t.dim = m.dim; t.array = m.array; t.ms = m.ms; t.lod = m.ll ? TexLod::Explicit : TexLod::Zero; t.handle = insn_.Bits(36, 13);
        std::vector<u32> comps;
        if (!ScalarMask(comps) || !TexCommon(t, false, !insn_.Bit(59))) return false;
        const u32 nc = TexCoords(m.dim);
        std::vector<u32> src;
        if (m.array) { // [layer] in ra; x, y in rb, rb+1
            const u32 ra = insn_.Bits(8, 8), rb = insn_.Bits(20, 8);
            src = {RegAt(ra, 0), RegAt(rb, 0), RegAt(rb, 1)};
        } else {
            src = ScalarSources(nc + (m.ms ? 1 : 0) + (m.ll ? 1 : 0) + (m.aoffi ? 1 : 0));
        }
        size_t k = 0;
        std::optional<u32> layer, lod, offset;
        if (m.array) layer = src[k++];
        std::vector<u32> coords;
        for (u32 c = 0; c < nc; ++c) coords.push_back(U(src[k++]));
        std::optional<u32> sample;
        if (m.ms) sample = src[k++];
        if (m.ll) lod = U(src[k++]);
        if (m.aoffi) offset = src[k++];
        ScalarResults(EmitTex(t, coords, layer, lod, std::nullopt, offset, {}, sample), comps);
        return true;
    }
    bool Tld4s() {
        const bool aoffi = insn_.Bit(51);
        TexInfo t;
        t.kind = TexKind::Gather; t.dim = TexDim::D2; t.shadow = insn_.Bit(50); t.gather_comp = static_cast<u8>(insn_.Bits(52, 2));
        t.handle = insn_.Bits(36, 13);
        if (!TexCommon(t, false, insn_.Bit(55))) return false;
        // sources: x, y, [offset], [depth reference]
        const std::vector<u32> src = ScalarSources(2 + (aoffi ? 1 : 0) + (t.shadow ? 1 : 0));
        std::optional<u32> dref, offset;
        size_t k = 2;
        if (aoffi) offset = src[k++];
        if (t.shadow) dref = src[k++];
        ScalarResults(EmitTex(t, {F(src[0]), F(src[1])}, std::nullopt, std::nullopt, dref, offset), {0, 1, 2, 3});
        return true;
    }
    // Vector forms (TEX, TLD, TLD4, TXQ): ra, ra+1, ... hold [layer] and the coordinates; rb,
    // rb+1, ... the rest in order (level or bias, then depth reference). Results: the components in
    // the mask (bits 31..34), in order, to rd, rd+1, ...
    TexDim VecDim() const { const u32 d = insn_.Bits(29, 2); return d == 0 ? TexDim::D1 : d == 1 ? TexDim::D2 : d == 2 ? TexDim::D3 : TexDim::Cube; }
    void VectorResults(u32 tex, u32 mask) {
        std::vector<u32> vals;
        for (u32 c = 0; c < 4; ++c) if (mask >> c & 1) vals.push_back(SampleComp(tex, c));
        const u32 rd = insn_.Bits(0, 8);
        for (size_t k = 0; k < vals.size(); ++k) SetReg(rd == 255 || rd + k >= 255 ? 255 : rd + static_cast<u32>(k), vals[k]);
    }
    bool VectorCommon(TexInfo& t, std::vector<u32>& coords, std::optional<u32>& layer, std::vector<u32>& rest, u32 nrest, bool float_coords) {
        const u32 ra = insn_.Bits(8, 8), rb = insn_.Bits(20, 8);
        u32 k = 0;
        if (t.array) layer = RegAt(ra, k++);
        for (u32 c = 0; c < TexCoords(t.dim); ++c) { const u32 r = RegAt(ra, k++); coords.push_back(float_coords ? F(r) : U(r)); }
        for (u32 j = 0; j < nrest; ++j) rest.push_back(RegAt(rb, j));
        return true;
    }
    // The .B forms: the handle is in a register, the first of rb (after the coordinates, as nouveau orders
    // the arguments for Maxwell), or of ra for TXD and TXQ. Handle(): the next of `rest`, or the immediate.
    bool bindless_ = false;
    void SetHandle(TexInfo& t, u32 value) { t.handle_value = U(value); }
    bool Tex() {
        const bool b = bindless_;
        const bool aoffi = insn_.Bit(b ? 36 : 54);
        const u32 lodm = insn_.Bits(b ? 37 : 55, 3);
        if (lodm == 4 || lodm == 5) return Unsupported("LOD mode " + std::to_string(lodm)); // (6, 7: LBA, LLA, read as LB and LL: as the Lichii compiler does)
        TexInfo t;
        t.kind = TexKind::Sample; t.dim = VecDim(); t.array = insn_.Bit(28); t.shadow = insn_.Bit(50);
        t.lod = lodm == 0 ? TexLod::Implicit : lodm == 1 ? TexLod::Zero : (lodm & 3) == 2 ? TexLod::Bias : TexLod::Explicit;
        if (b) SetHandle(t, RegAt(insn_.Bits(20, 8), 0)); else t.handle = insn_.Bits(36, 13);
        const u32 mask = insn_.Bits(31, 4);
        if (t.dim == TexDim::D3 && t.array) return Unsupported("3D array texture");
        if (!TexCommon(t, insn_.Bit(35), false)) return false;
        if (aoffi && t.dim == TexDim::Cube) return Unsupported("texel offsets on a cube texture");
        const bool has_lod = t.lod == TexLod::Bias || t.lod == TexLod::Explicit;
        std::vector<u32> coords, rest;
        std::optional<u32> layer, lod, dref, offset;
        VectorCommon(t, coords, layer, rest, b + (has_lod ? 1 : 0) + (aoffi ? 1 : 0) + (t.shadow ? 1 : 0), true);
        size_t k = b;
        if (has_lod) lod = F(rest[k++]);
        if (aoffi) offset = rest[k++];
        if (t.shadow) dref = rest[k++];
        VectorResults(EmitTex(t, coords, layer, lod, dref, offset), mask);
        return true;
    }
    bool Tld() {
        const bool aoffi = insn_.Bit(35);
        if (insn_.Bit(54)) return Unsupported("TLD.CL");
        TexInfo t;
        t.kind = TexKind::Fetch; t.dim = VecDim(); t.array = insn_.Bit(28); t.lod = insn_.Bit(55) ? TexLod::Explicit : TexLod::Zero;
        const bool b = bindless_;
        if (b) SetHandle(t, RegAt(insn_.Bits(20, 8), 0)); else t.handle = insn_.Bits(36, 13);
        t.ms = insn_.Bit(50); // the sample index comes last in rb: level, offsets, sample (as the Lichii compiler reads them)
        if (t.dim == TexDim::Cube) return Unsupported("fetch from a cube texture");
        if (t.dim == TexDim::D3 && t.array) return Unsupported("3D array texture");
        if (t.ms && t.dim != TexDim::D2) return Unsupported("a multisample fetch from a 1D or 3D texture");
        if (t.ms && t.lod == TexLod::Explicit) return Unsupported("a multisample fetch with a level");
        if (!TexCommon(t, false, false)) return false;
        std::vector<u32> coords, rest;
        std::optional<u32> layer, lod, offset, sample;
        VectorCommon(t, coords, layer, rest, b + (t.ms ? 1 : 0) + (t.lod == TexLod::Explicit ? 1 : 0) + (aoffi ? 1 : 0), false);
        size_t k = b;
        if (t.lod == TexLod::Explicit) lod = U(rest[k++]);
        if (aoffi) offset = rest[k++];
        if (t.ms) sample = rest[k++];
        VectorResults(EmitTex(t, coords, layer, lod, std::nullopt, offset, {}, sample), insn_.Bits(31, 4));
        return true;
    }
    bool Tld4() {
        const bool b = bindless_, ptp = insn_.Bit(b ? 37 : 55), aoffi = insn_.Bit(b ? 36 : 54);
        if (ptp && aoffi) return Unsupported("one and four texel offsets");
        TexInfo t;
        t.kind = TexKind::Gather; t.dim = VecDim(); t.array = insn_.Bit(28); t.shadow = insn_.Bit(50);
        t.gather_comp = static_cast<u8>(insn_.Bits(b ? 38 : 56, 2));
        if (b) SetHandle(t, RegAt(insn_.Bits(20, 8), 0)); else t.handle = insn_.Bits(36, 13);
        if (t.dim != TexDim::D2 && t.dim != TexDim::Cube) return Unsupported("gather from a 1D or 3D texture");
        if (!TexCommon(t, insn_.Bit(35), false)) return false;
        if ((aoffi || ptp) && t.dim == TexDim::Cube) return Unsupported("texel offsets on a cube texture");
        std::vector<u32> coords, rest;
        std::optional<u32> layer, dref, offset;
        VectorCommon(t, coords, layer, rest, b + (aoffi ? 1 : 0) + (ptp ? 2 : 0) + (t.shadow ? 1 : 0), true);
        size_t k = b;
        if (aoffi) offset = rest[k++];
        if (ptp) { // four offsets, x and y of 8 bits each in two registers: component i is the texel (0, 0) of a gather at offset i
            const u32 offs[2] = {rest[k], rest[k + 1]};
            if (t.shadow) dref = rest[k + 2];
            std::vector<u32> vals;
            for (u32 c = 0; c < 4; ++c) {
                const u32 pair = U(offs[c / 2]), at = c % 2 ? U(Opcode::ShrU, {pair, ImmU(16)}) : pair;
                const u32 v = Comp(EmitTex(t, coords, layer, std::nullopt, dref, at), 3); // (Vulkan's order: 01, 11, 10, 00)
                if (insn_.Bits(31, 4) >> c & 1) vals.push_back(v);
            }
            const u32 rd = insn_.Bits(0, 8);
            for (size_t i = 0; i < vals.size(); ++i) SetReg(rd == 255 || rd + i >= 255 ? 255 : rd + static_cast<u32>(i), vals[i]);
            return true;
        }
        if (t.shadow) dref = rest[k++];
        VectorResults(EmitTex(t, coords, layer, std::nullopt, dref, offset), insn_.Bits(31, 4));
        return true;
    }

    // TXD (explicit gradients): ra, ra+1, ... hold the coordinates, then (arrays) the layer with the
    // offsets in its upper 16 bits, or (offsets without an array) the offsets << 16; rb, rb+1, ...
    // hold d/dx and d/dy of each coordinate in turn (nouveau's GM107 layout).
    bool Txd() {
        TexInfo t;
        t.kind = TexKind::Sample; t.dim = VecDim(); t.array = insn_.Bit(28); t.lod = TexLod::Grad;
        const u32 b = bindless_; // the handle comes before the coordinates
        if (b) SetHandle(t, RegAt(insn_.Bits(8, 8), 0)); else t.handle = insn_.Bits(36, 13);
        const bool aoffi = insn_.Bit(35);
        if (t.dim == TexDim::D3 || t.dim == TexDim::Cube) return Unsupported("TXD on a 3D or cube texture");
        if (!TexCommon(t, false, false)) return false;
        const u32 ra = insn_.Bits(8, 8), rb = insn_.Bits(20, 8), nc = TexCoords(t.dim);
        std::vector<u32> coords, grads;
        for (u32 c = 0; c < nc; ++c) coords.push_back(F(RegAt(ra, b + c)));
        std::optional<u32> layer, offset;
        if (t.array || aoffi) {
            const u32 w = RegAt(ra, b + nc);
            if (t.array) layer = w;
            if (aoffi) offset = Emit(Opcode::ShrU, Type::U32, {w, ImmU(16)});
        }
        for (u32 c = 0; c < 2 * nc; ++c) grads.push_back(RegAt(rb, c));
        VectorResults(EmitTex(t, coords, layer, std::nullopt, std::nullopt, offset, grads), insn_.Bits(31, 4));
        return true;
    }

    // ---- storage images (ir.h: they become global memory accesses) -----------------------------
    // Common fields: the image type in bits 33..35 (1D, buffer, 1D array, 2D, 2D array, 3D), .D (raw
    // data) in bit 52 against .P (converted from or to the image's format), what happens outside the
    // image in bits 49..50, and the handle: an immediate in bits 36..48 when bit 51 is set, else the
    // register in bits 39..46 (envydis; nouveau's GM107 emitter). Coordinates are in ra and the
    // registers after it, an array's layer last. Outside the image loads give 0 and stores and atomics
    // are dropped (.IGN; .TRAP would stop the channel: treated the same).
    // .BA (raw accesses): x counts bytes instead of texels.
    struct ImageAccess {
        std::pair<u32, u32> addr;
        u32 inside = 0;
        u32 shape = 0;
        u32 use = 0;
    };
    u32 ImgWord(u32 use, u32 word) { return Emit(Opcode::ImageParam, Type::U32, {}, use << 4 | word); }
    u32 Below(u32 a, u32 b) { return Emit(Opcode::ICmp, Type::U1, {a, b}, I_Lt); }
    static u32 ShapeBytes(u32 shape) {
        switch (shape & 0x7F) {
        case 0x01: return 16; case 0x02: return 12; case 0x03: case 0x04: case 0x30: return 8; case 0x15: case 0x18: case 0x1b: case 0x3a: return 2; case 0x1d: return 1;
        case 0x10: case 0x11: case 0x17: case 0x25: case 0x26: case 0x28: case 0x0b: case 0x1a: return 16; // compressed: a block is an element
        case 0x06: case 0x0a: case 0x19: case 0x24: case 0x27: return 8;
        default: return (shape & 0x7F) >= 0x40 ? 16 : 4;
        }
    }
    // The address of the texel at the coordinates. access: bytes a raw access reads or writes (0: the texel).
    bool Image(bool typed, bool bytes_x, u32 access, ImageAccess& out, bool imm_only = false) {
        ImageUse use;
        const u32 target = insn_.Bits(33, 3);
        if (target > 5) return Unsupported("image type " + std::to_string(target));
        use.dim = target <= 2 ? TexDim::D1 : target == 5 ? TexDim::D3 : TexDim::D2;
        use.array = target == 2 || target == 4;
        use.buffer = target == 1;
        use.typed = typed;
        if (insn_.Bits(49, 2) == 3 && !imm_only) return Unsupported("the reserved out-of-bounds mode");
        if (image_handle_) { use.handle = image_handle_->handle; use.handle_value = image_handle_->handle_value; }
        else if (imm_only || insn_.Bit(51)) use.handle = insn_.Bits(36, 13);
        else if (insn_.Bits(39, 8) == 255) return Unsupported("an image handle in RZ");
        else use.handle_value = Reg(insn_.Bits(39, 8));
        const u32 id = static_cast<u32>(p_.images.size());
        if (id >= 1024) return Unsupported("too many images");
        p_.images.push_back(use);
        out.use = id;
        const u32 shape = id < shapes_.size() && shapes_[id] & kShapeKnown ? shapes_[id] : 0x0Fu | 4u << 7;
        out.shape = shape;
        const u32 size = ShapeBytes(shape), ra = insn_.Bits(8, 8);
        const u32 nc = use.dim == TexDim::D1 ? 1 : 2; // the coordinates within a slice
        const u32 x = RegAt(ra, 0), y = nc > 1 ? RegAt(ra, 1) : ImmU(0);
        const bool third = use.array || use.dim == TexDim::D3;
        const u32 z = third ? RegAt(ra, nc) : ImmU(0);
        const u32 width = ImgWord(id, ImgWidth);
        u32 inside, xb;
        if (bytes_x) { // the whole access within the row
            xb = U(Opcode::And, {x, ImmU(~(std::max(access, 1u) - 1))});
            inside = Below(xb, U(Opcode::IMul, {width, ImmU(size)}));
        } else {
            inside = Below(x, width);
            xb = size == 1 ? x : U(Opcode::IMul, {x, ImmU(size)});
        }
        auto both = [&](u32 a, u32 b) { return Emit(Opcode::LAnd, Type::U1, {a, b}); };
        if (nc > 1) inside = both(inside, Below(y, ImgWord(id, ImgHeight)));
        if (third) inside = both(inside, Below(z, ImgWord(id, ImgLayers)));
        u32 off;
        if (shape & kShapeLinear) {
            off = nc > 1 ? U(Opcode::IAdd, {U(Opcode::IMul, {y, ImgWord(id, ImgStride)}), xb}) : xb;
        } else { // gpu/block_linear.h
            auto bits = [&](u32 v, u32 mask, u32 up) { const u32 m = U(Opcode::And, {v, ImmU(mask)}); return up ? U(Opcode::Shl, {m, ImmU(up)}) : m; };
            // within a GOB: x 5, y 2..1, x 4, y 0, x 3..0 (from bit 8 down); the Switch 2: x 5, y 2, x 4, y 1..0, x 3..0
            off = U(Opcode::Or, {bits(xb, 0x0F, 0), U(Opcode::Or, {bits(xb, 0x10, desktop_gobs_ ? 2 : 1), bits(xb, 0x20, 3)})});
            u32 gob = U(Opcode::ShrU, {xb, ImmU(6)}); // the GOB's block
            const u32 bh = ImgWord(id, ImgBlockHeight), bd = ImgWord(id, ImgBlockDepth);
            const u32 block_log2 = U(Opcode::IAdd, {bh, bd});
            u32 in_block = ImmU(0);
            if (nc > 1) {
                off = U(Opcode::Or, {off, desktop_gobs_ ? U(Opcode::Or, {bits(y, 3, 4), bits(y, 4, 5)}) : U(Opcode::Or, {bits(y, 1, 4), bits(y, 6, 5)})});
                const u32 row = U(Opcode::ShrU, {y, ImmU(3)}), block_row = U(Opcode::ShrU, {row, bh});
                gob = U(Opcode::IAdd, {gob, U(Opcode::IMul, {block_row, ImgWord(id, ImgStride)})});
                in_block = U(Opcode::And, {row, U(Opcode::Not, {U(Opcode::Shl, {ImmU(~0u), bh})})});
            }
            if (use.dim == TexDim::D3) {
                const u32 zb = U(Opcode::And, {z, U(Opcode::Not, {U(Opcode::Shl, {ImmU(~0u), bd})})});
                in_block = U(Opcode::Or, {in_block, U(Opcode::Shl, {zb, bh})});
                off = U(Opcode::IAdd, {off, U(Opcode::IMul, {U(Opcode::ShrU, {z, bd}), ImgWord(id, ImgSliceBytes)})});
            }
            const u32 gobs = U(Opcode::IAdd, {U(Opcode::Shl, {gob, block_log2}), in_block});
            off = U(Opcode::IAdd, {off, U(Opcode::Shl, {gobs, ImmU(9)})});
        }
        if (use.array) off = U(Opcode::IAdd, {off, U(Opcode::IMul, {z, ImgWord(id, ImgLayerBytes)})});
        const u32 lo0 = ImgWord(id, ImgAddrLo);
        const u32 lo = U(Opcode::IAdd, {lo0, off});
        const u32 carry = Emit(Opcode::Select, Type::U32, {Below(lo, lo0), ImmU(1), ImmU(0)});
        out.addr = {lo, U(Opcode::IAdd, {ImgWord(id, ImgAddrHi), carry})};
        out.inside = guard_ ? both(inside, *guard_) : inside;
        p_.uses_global = true;
        return true;
    }
    u32 Within(Opcode op, Type t, std::vector<u32> args, u32 cond, u32 imm = 0) { // done only where cond holds
        args.push_back(cond);
        const u32 id = Emit(op, t, {}, imm);
        for (u32 a : args) p_.insts[id].args[p_.insts[id].nargs++] = a;
        p_.insts[id].guarded = true;
        return id;
    }
    // An access to a texel of image `use` (Inst::aux tells which).
    u32 Texel(u32 use, Opcode op, Type t, std::vector<u32> args, u32 cond, u32 imm = 0) {
        const u32 id = Within(op, t, std::move(args), cond, imm);
        p_.insts[id].aux = use + 1;
        return id;
    }
    // The components of a format, from the lowest bit: how many, their widths and which component each is.
    struct Layout { u32 n = 0; u8 bits[4] = {}; };
    static Layout FormatLayout(u32 components) {
        switch (components) {
        case 0x01: return {4, {32, 32, 32, 32}};
        case 0x02: return {3, {32, 32, 32}};
        case 0x03: return {4, {16, 16, 16, 16}};
        case 0x04: return {2, {32, 32}};
        case 0x08: return {4, {8, 8, 8, 8}};
        case 0x09: return {4, {10, 10, 10, 2}};
        case 0x0c: return {2, {16, 16}};
        case 0x0f: return {1, {32}};
        case 0x15: return {3, {5, 6, 5}};
        case 0x18: return {2, {8, 8}};
        case 0x1b: return {1, {16}};
        case 0x1d: return {1, {8}};
        case 0x21: return {3, {11, 11, 10}};
        default: return {};
        }
    }
    bool Suld() {
        const bool raw = insn_.Bit(52);
        const u32 rd = insn_.Bits(0, 8);
        ImageAccess a;
        if (raw) {
            const u32 size = insn_.Bits(20, 3); // u8, s8, u16, s16, 32, 64, 128 bits
            if (size == 7) return Unsupported("size 7");
            const u32 n = size < 4 ? 1 : 1u << (size - 4);
            if (n > 1 && rd != 255 && rd % n) return Unsupported("a misaligned register");
            if (!Image(false, insn_.Bit(23), size < 4 ? 1u << (size / 2) : 4 * n, a)) return false;
            std::vector<u32> v;
            for (u32 k = 0; k < n; ++k) { const auto ak = Offset4(a.addr, k); v.push_back(Texel(a.use, Opcode::GlobalLoad, Type::U32, {ak.first, ak.second}, a.inside)); }
            if (size < 4) v[0] = SmallLoad(v[0], a.addr.first, size >= 2, size % 2);
            for (u32 k = 0; k < n; ++k) SetReg(rd == 255 ? 255 : rd + k, v[k]);
            return true;
        }
        const u32 mask = insn_.Bits(20, 4);
        if (!Image(true, false, 0, a)) return false;
        const Layout l = FormatLayout(a.shape & 0x7F);
        const u32 type = a.shape >> 7 & 7, bytes = ShapeBytes(a.shape);
        if (!l.n) return Unsupported("a formatted load from an image of format " + Hex(a.shape & 0x7F));
        u32 w[4];
        for (u32 k = 0; k < (bytes + 3) / 4; ++k) { const auto ak = Offset4(a.addr, k); w[k] = Texel(a.use, Opcode::GlobalLoad, Type::U32, {ak.first, ak.second}, a.inside); }
        if (bytes < 4) w[0] = SmallLoad(w[0], a.addr.first, bytes == 2, false);
        std::vector<u32> out;
        u32 at = 0;
        for (u32 c = 0; c < 4; ++c) {
            u32 v;
            if (c >= l.n) { // components the format does not have: 0, and 1 for alpha
                v = ImmU(c < 3 ? 0 : type == 3 || type == 4 ? 1 : 0x3F800000u);
                v = Emit(Opcode::Select, Type::U32, {a.inside, v, ImmU(0)});
            } else {
                v = Component(w[at / 32], at % 32, l.bits[c], type);
                at += l.bits[c];
            }
            if (mask >> c & 1) out.push_back(v);
        }
        for (size_t k = 0; k < out.size(); ++k) SetReg(rd == 255 || rd + k >= 255 ? 255 : rd + static_cast<u32>(k), out[k]);
        return true;
    }
    // One component of a texel, `bits` wide at bit `at` of w, as its register value.
    u32 Component(u32 w, u32 at, u32 bits, u32 type) {
        auto field = [&](bool sign) {
            if (bits == 32) return w;
            const u32 up = at + bits == 32 ? w : U(Opcode::Shl, {w, ImmU(32 - bits - at)});
            return U(sign ? Opcode::ShrS : Opcode::ShrU, {up, ImmU(32 - bits)});
        };
        switch (type) {
        case 3: return field(true);
        case 4: return field(false);
        case 7:
            if (bits == 32) return w;
            if (bits == 16) return U(Emit(Opcode::HalfToF32, Type::F32, {field(false)}, 0));
            return U(Emit(Opcode::HalfToF32, Type::F32, {U(Opcode::Shl, {field(false), ImmU(15 - bits)})}, 0)); // 11 and 10 bits: no sign, 5 bits of exponent
        case 1: { // the most negative value is -1 too
            const u32 v = Quotient(Emit(Opcode::CvtSToF, Type::F32, {field(true)}), static_cast<float>((1u << (bits - 1)) - 1));
            return U(Emit(Opcode::FMax, Type::F32, {v, ImmF(0xBF800000u)}));
        }
        default: return U(Quotient(Emit(Opcode::CvtUToF, Type::F32, {field(false)}), static_cast<float>((1u << bits) - 1)));
        }
    }
    // x / d, rounded as a division: the product with 1 / d, corrected by its remainder.
    u32 Quotient(u32 x, float d) {
        const u32 r = ImmF(std::bit_cast<u32>(1.0f / d));
        const u32 q = Emit(Opcode::FMul, Type::F32, {x, r});
        const u32 rem = Emit(Opcode::FFma, Type::F32, {q, ImmF(std::bit_cast<u32>(-d)), x});
        return Emit(Opcode::FFma, Type::F32, {rem, r, q});
    }
    // A register value as a component's bits (in the low bits). Integers too large for the component are
    // clamped to its range (assumed: CUDA describes sust.p so); values between two of an 11- or 10-bit
    // float are rounded towards zero after the rounding to 16 bits.
    u32 Encode(u32 v, u32 bits, u32 type) {
        if (bits == 32) return v;
        const u32 all = (1u << bits) - 1, top = 1u << (bits - 1);
        auto lower = [&](u32 a, u32 limit, bool sign) { return Emit(Opcode::Select, Type::U32, {Emit(Opcode::ICmp, Type::U1, {a, ImmU(limit)}, I_Gt | (sign ? kIcmpSigned : 0u)), ImmU(limit), a}); };
        auto raise = [&](u32 a, u32 limit) { return Emit(Opcode::Select, Type::U32, {Emit(Opcode::ICmp, Type::U1, {a, ImmU(limit)}, I_Lt | kIcmpSigned), ImmU(limit), a}); };
        switch (type) {
        case 4: return lower(v, all, false);
        case 3: return U(Opcode::And, {raise(lower(v, top - 1, true), 0u - top), ImmU(all)});
        case 7: {
            if (bits == 16) return Emit(Opcode::F32ToHalf, Type::U32, {F(v)});
            // no sign: negative values are 0, a NaN stays one
            const u32 x = F(v), nan = Emit(Opcode::FCmp, Type::U1, {x, x}, F_Nan);
            const u32 pos = Emit(Opcode::Select, Type::F32, {nan, x, Emit(Opcode::FMax, Type::F32, {x, ImmF(0)})});
            return U(Opcode::And, {U(Opcode::ShrU, {Emit(Opcode::F32ToHalf, Type::U32, {pos}), ImmU(15 - bits)}), ImmU(all)});
        }
        case 1: {
            const u32 x = F(v), nan = Emit(Opcode::FCmp, Type::U1, {x, x}, F_Nan);
            u32 y = Emit(Opcode::FMin, Type::F32, {Emit(Opcode::FMax, Type::F32, {x, ImmF(0xBF800000u)}), ImmF(0x3F800000u)});
            y = Emit(Opcode::Select, Type::F32, {nan, ImmF(0), y});
            y = Emit(Opcode::FRound, Type::F32, {Emit(Opcode::FMul, Type::F32, {y, ImmF(std::bit_cast<u32>(static_cast<float>(top - 1)))})}, 0);
            return U(Opcode::And, {Emit(Opcode::CvtFToS, Type::U32, {y}), ImmU(all)});
        }
        default: {
            const u32 y = Emit(Opcode::FMul, Type::F32, {Emit(Opcode::FSaturate, Type::F32, {F(v)}), ImmF(std::bit_cast<u32>(static_cast<float>(all)))});
            return Emit(Opcode::CvtFToU, Type::U32, {Emit(Opcode::FRound, Type::F32, {y}, 0)});
        }
        }
    }
    void StoreSmall(const ImageAccess& a, u32 value, bool half) { // as STG's: its neighbours in the word are kept
        const SmallStore p = Small(a.addr.first, value, half);
        Texel(a.use, Opcode::GlobalAtomic, Type::U32, {a.addr.first, a.addr.second, p.keep}, a.inside, AtomAnd);
        Texel(a.use, Opcode::GlobalAtomic, Type::U32, {a.addr.first, a.addr.second, p.bits}, a.inside, AtomOr);
    }
    bool Sust() {
        const bool raw = insn_.Bit(52);
        const u32 rs = insn_.Bits(0, 8);
        ImageAccess a;
        if (raw) {
            const u32 size = insn_.Bits(20, 3);
            if (size == 7) return Unsupported("size 7");
            const u32 n = size < 4 ? 1 : 1u << (size - 4);
            if (n > 1 && rs != 255 && rs % n) return Unsupported("a misaligned register");
            if (!Image(false, insn_.Bit(23), size < 4 ? 1u << (size / 2) : 4 * n, a)) return false;
            if (size < 4) { StoreSmall(a, RegAt(rs, 0), size >= 2); return true; }
            for (u32 k = 0; k < n; ++k) { const auto ak = Offset4(a.addr, k); Texel(a.use, Opcode::GlobalStore, Type::Void, {ak.first, ak.second, RegAt(rs, k)}, a.inside); }
            return true;
        }
        // the components in the mask come from one register after the other; the others are written as zero (the Lichii compiler)
        const u32 mask = insn_.Bits(20, 4);
        if (!mask) return Unsupported("a formatted store of no component");
        const auto component = [&](u32 c) { return mask >> c & 1 ? RegAt(rs, static_cast<u32>(std::popcount(mask & ((1u << c) - 1)))) : ImmU(0); };
        if (!Image(true, false, 0, a)) return false;
        const Layout l = FormatLayout(a.shape & 0x7F);
        const u32 type = a.shape >> 7 & 7, bytes = ShapeBytes(a.shape);
        if (!l.n) return Unsupported("a formatted store to an image of format " + Hex(a.shape & 0x7F));
        std::vector<u32> w((bytes + 3) / 4, ~0u);
        u32 at = 0;
        for (u32 c = 0; c < l.n; ++c) {
            u32 v = Encode(component(c), l.bits[c], type);
            if (at % 32) v = U(Opcode::Shl, {v, ImmU(at % 32)});
            u32& word = w[at / 32];
            word = word == ~0u ? v : U(Opcode::Or, {word, v});
            at += l.bits[c];
        }
        if (bytes < 4) { StoreSmall(a, w[0], bytes == 2); return true; }
        for (u32 k = 0; k < w.size(); ++k) { const auto ak = Offset4(a.addr, k); Texel(a.use, Opcode::GlobalStore, Type::Void, {ak.first, ak.second, w[k]}, a.inside); }
        return true;
    }
    // SUATOM: the operation in bits 29..32, the type in 36..38 (the form with the handle in a register
    // or an immediate, 0xea60) or 51..53 (0xea00: always an immediate); compare-and-swap 0xeac0, 0xea80.
    bool Suatom() {
        const u32 form = static_cast<u32>(insn_.raw >> 53) & 7; // ea00 0, ea20 1, ea60 3, ea80 4, eaa0 5, eac0 6
        const bool imm_form = !(form & 2), cas = form >= 4;
        // (0xea60 with bit 51: nouveau puts an immediate handle over the type field, which is then U32)
        const u32 type = imm_form ? insn_.Bits(51, 2) : insn_.Bit(51) ? 0 : insn_.Bits(36, 3);
        u32 op = AtomCas;
        if (cas ? type > 1 && !Unsupported("a 64-bit compare-and-swap") : !AtomOp(insn_.Bits(29, 4), type, op)) return false;
        ImageAccess a;
        if (!Image(false, insn_.Bit(28), 4, a, imm_form)) return false;
        const u32 rb = insn_.Bits(20, 8);
        const u32 old = cas ? Texel(a.use, Opcode::GlobalAtomic, Type::U32, {a.addr.first, a.addr.second, RegAt(rb, 0), RegAt(rb, 1)}, a.inside, op)
                            : Texel(a.use, Opcode::GlobalAtomic, Type::U32, {a.addr.first, a.addr.second, RegAt(rb, 0)}, a.inside, op);
        SetReg(insn_.Bits(0, 8), old);
        return true;
    }
    bool Sured() { // as SUATOM, with no result: the operation in bits 24..26, the value in rd
        if (insn_.Bits(20, 4)) return Unsupported("a type other than U32 (bits 20..23: not documented)");
        u32 op;
        if (!AtomOp(insn_.Bits(24, 3), 0, op)) return false;
        ImageAccess a;
        if (!Image(false, false, 4, a)) return false;
        Texel(a.use, Opcode::GlobalAtomic, Type::U32, {a.addr.first, a.addr.second, RegAt(insn_.Bits(0, 8), 0)}, a.inside, op);
        return true;
    }
    // Handles in registers: each must be a copy of a constant buffer word, which then names the texture.
    void ResolveHandles() {
        std::set<u32> values;
        for (const TexInfo& t : p_.tex) if (t.handle_value != ~0u) values.insert(t.handle_value);
        for (const ImageUse& u : p_.images) if (u.handle_value != ~0u) values.insert(u.handle_value);
        if (values.empty()) return;
        std::map<u32, std::string> others;
        const auto words = TraceCbufWords(p_, values, others);
        auto resolve = [&](u32& value, u32& handle, u32* count) {
            auto it = words.find(value);
            if (it == words.end()) {
                ir::HandleExpr made; // computed, but the same for the whole draw (out of a table in memory, say)
                if (made.steps = TraceDrawValue(p_, value); !made.steps.empty()) {
                    const auto known = std::find(p_.handle_exprs.begin(), p_.handle_exprs.end(), made);
                    handle = kHandleExpr | static_cast<u32>(known - p_.handle_exprs.begin());
                    if (known == p_.handle_exprs.end()) p_.handle_exprs.push_back(std::move(made));
                    value = ~0u;
                    return true;
                }
                if (texture_pool && count) { handle = kHandlePool; return true; } // whatever it is, when the program runs
                offset_ = p_.insts[value].guest_offset;
                p_.unsupported.push_back({offset_, 0, "a texture handle at " + Hex(offset_) + " that is not made of constant buffer words: " + others[value]});
                return false;
            }
            // Every handle the value can be: one of some, by the way the program took, each perhaps an element of an array.
            std::vector<ir::HandleExpr> all;
            for (const ir::HandleExpr& x : it->second) {
                u32 n = 1;
                const bool indexed = std::any_of(x.terms.begin(), x.terms.end(), [](const auto& t) { return t.stride != 0; });
                if (indexed) n = x.count ? std::min(x.count, kTextureArray * 2) : kTextureArray;
                for (const auto& t : x.terms) if (t.stride) n = std::min(n, (0x10000 - t.offset + t.stride - 1) / t.stride);
                for (u32 k = 0; k < n; ++k) {
                    ir::HandleExpr one = x;
                    one.count = one.index = 0;
                    for (auto& t : one.terms) { t.offset += k * t.stride; t.stride = 0; }
                    if (all.size() < kTextureArray * 2 && std::find(all.begin(), all.end(), one) == all.end()) all.push_back(std::move(one));
                }
            }
            if (all.size() > 1) {
                if (!count) {
                    offset_ = p_.insts[value].guest_offset;
                    p_.unsupported.push_back({offset_, 0, "an array of storage images at " + Hex(offset_)});
                    return false;
                }
                *count = static_cast<u32>(all.size());
                auto known = std::search(p_.handle_exprs.begin(), p_.handle_exprs.end(), all.begin(), all.end());
                handle = kHandleExpr | static_cast<u32>(known - p_.handle_exprs.begin());
                if (known == p_.handle_exprs.end()) p_.handle_exprs.insert(p_.handle_exprs.end(), all.begin(), all.end());
                for (u32 k = 0; k < *count; ++k) p_.array_handles.insert(handle + k);
                value = ~0u;
                return true;
            }
            const ir::HandleExpr& x = all[0];
            if (x.terms.size() == 1 && x.terms[0].mask == ~0u && !x.terms[0].shift && !x.constant) handle = CbufHandle(x.terms[0].slot, x.terms[0].offset);
            else {
                const auto known = std::find(p_.handle_exprs.begin(), p_.handle_exprs.end(), x);
                handle = kHandleExpr | static_cast<u32>(known - p_.handle_exprs.begin());
                if (known == p_.handle_exprs.end()) p_.handle_exprs.push_back(x);
            }
            value = ~0u;
            return true;
        };
        for (ImageUse& u : p_.images) if (u.handle_value != ~0u) resolve(u.handle_value, u.handle, nullptr);
        for (TexInfo& t : p_.tex)
            if (t.handle_value != ~0u && resolve(t.handle_value, t.handle, &t.count)) {
                if (!t.pool()) { UseTexture(t); continue; }
                if (t.kind == TexKind::QuerySize) // (the kind of image is that of another use of the same handle)
                    for (const TexInfo& o : p_.tex) if (o.kind != TexKind::QuerySize && o.pool() && o.handle_value == t.handle_value) { t.dim = o.dim; t.array = o.array; t.shadow = o.shadow; break; }
                if (t.ms) { offset_ = p_.insts[t.handle_value].guest_offset; Unsupported("a multisampled texture whose handle comes from memory"); continue; }
                t.handle = kHandlePool | ir::PoolKind(t.dim, t.array, t.shadow);
                p_.uses_pool = true;
            }
        for (TexInfo& t : p_.tex) if (t.pool()) t.handle_value = ~0u;
        for (Inst& in : p_.insts)
            if (in.op == Opcode::Tex && !p_.tex[in.imm].count && !p_.tex[in.imm].pool() && p_.tex[in.imm].select_arg >= 0) {
                in.nargs = static_cast<u8>(p_.tex[in.imm].select_arg);
                p_.tex[in.imm].select_arg = -1;
            }
    }

    template <typename F2> bool Bindless(F2 f) { bindless_ = true; const bool ok = f(); bindless_ = false; return ok; }
    // TMML.LOD: the level of detail an implicit sample would use. Component 0: the computed level (signed),
    // component 1: the level read (within the texture's), both in 8.8 fixed point (nouveau: the results are
    // converted from 16 bits and divided by 256).
    bool Tmml() {
        if (!IsPixel()) return Unsupported("TMML outside a pixel program");
        const u32 mask = insn_.Bits(31, 4);
        if (mask & 12) return Unsupported("TMML results other than the two levels");
        TexInfo t;
        t.kind = TexKind::QueryLod; t.dim = VecDim(); t.array = insn_.Bit(28);
        if (bindless_) SetHandle(t, RegAt(insn_.Bits(20, 8), 0)); else t.handle = insn_.Bits(36, 13);
        if (!TexCommon(t, insn_.Bit(35), false)) return false;
        std::vector<u32> coords, rest;
        std::optional<u32> layer;
        VectorCommon(t, coords, layer, rest, 0, true);
        const u32 q = EmitTex(t, coords, std::nullopt, std::nullopt, std::nullopt);
        std::vector<u32> vals;
        for (u32 c = 0; c < 2; ++c) {
            if (!(mask >> c & 1)) continue;
            const u32 fixed = Emit(Opcode::FMul, Type::F32, {F(Comp(q, c ? 0 : 1)), ImmF(0x43800000u)}); // (Vulkan: the level read, then the computed one)
            vals.push_back(Emit(Opcode::CvtFToS, Type::U32, {Emit(Opcode::FRound, Type::F32, {fixed}, 0)}));
        }
        const u32 rd = insn_.Bits(0, 8);
        for (size_t k = 0; k < vals.size(); ++k) SetReg(rd == 255 || rd + k >= 255 ? 255 : rd + static_cast<u32>(k), vals[k]);
        return true;
    }
    bool Txq() {
        const u32 query = insn_.Bits(22, 6);
        if (query != 1) return Unsupported("TXQ query " + std::to_string(query) + " (only the dimensions are translated)");
        TexInfo t;
        t.kind = TexKind::QuerySize; t.lod = TexLod::Explicit;
        if (bindless_) SetHandle(t, RegAt(insn_.Bits(8, 8), 0)); else t.handle = insn_.Bits(36, 13);
        t.mask = static_cast<u8>(insn_.Bits(31, 4));
        const u32 lod = RegAt(insn_.Bits(8, 8), bindless_);
        VectorResults(EmitTex(t, {}, std::nullopt, lod, std::nullopt), t.mask);
        return true;
    }
    // TXQ does not say which kind of image it asks about: the program's other uses of the handle
    // do. Components the image does not have (beyond its size's, w = levels) are refused.
    void Finish() {
        ResolveHandles();
        for (size_t k = 0; k < p_.insts.size(); ++k) {
            const Inst& in = p_.insts[k];
            if (in.op != Opcode::Tex) continue;
            TexInfo& t = p_.tex[in.imm];
            if (t.kind != TexKind::QuerySize || t.pool()) continue;
            auto it = p_.textures.find(t.handle);
            offset_ = in.guest_offset;
            insn_ = Insn{};
            insn_.op = Op::TXQ;
            if (it == p_.textures.end() && t.count) { Unsupported("a size query of an array of textures the program does not sample"); continue; }
            if (it == p_.textures.end()) { // a storage image, or a texture the program only asks about: its record answers
                ImageUse u;
                u.handle = t.handle;
                u.query = true;
                t.image = static_cast<int>(p_.images.size());
                p_.images.push_back(u);
                continue;
            }
            t.dim = it->second.dim; t.array = it->second.array; t.shadow = it->second.shadow; t.ms = it->second.ms;
            const u32 n = (t.dim == TexDim::Cube ? 2 : TexCoords(t.dim)) + (t.array ? 1 : 0);
            for (u32 c = n; c < 3; ++c)
                if (t.mask >> c & 1) { Unsupported("size component " + std::to_string(c) + ", which this kind of texture does not have"); break; }
        }
    }


    // Derivatives. Compilers compute d/dx as SHFL.BFLY (lane xor 1, within the quad: 0x1c03) of the
    // value, then FSWZADD of the shuffled and the own value with the quad operation SUB, SUBR, SUB,
    // SUBR (0x99); d/dy with lane xor 2 and SUB, SUB, SUBR, SUBR (0xa5) (nouveau's lowering of
    // DFDX/DFDY for Maxwell). NEXUS translates that pair as a fine derivative and refuses other uses
    // of FSWZADD. SHFL itself reads another lane of the device's subgroup (PTX ISA, "shfl": minimum and
    // maximum lane from the bound and the mask, a thread's own value when the lane is outside them).
    bool Shfl() {
        const u32 mode = insn_.Bits(30, 2), rd = insn_.Bits(0, 8), ra = insn_.Bits(8, 8), pd = insn_.Bits(48, 3);
        const bool imm_lane = insn_.Bit(28), imm_bound = insn_.Bit(29);
        const u32 value = RegAt(ra, 0);
        if (imm_lane && imm_bound && mode == 3 && insn_.Bits(34, 13) == 0x1c03 && insn_.Bits(20, 5) - 1 < 3) { // across the quad
            const u32 lane = insn_.Bits(20, 5);
            const u32 v = Emit(Opcode::Shuffle, Type::U32, {value, ImmU(0)}, lane);
            SetPred(pd, ImmB(true));
            SetReg(rd, v);
            if (IsPixel() && !guard_ && rd != 255 && ra != 255 && rd != ra && lane < 3) shfl_[rd] = {ra, lane};
            return true;
        }
        const u32 pick = U(Opcode::And, {imm_lane ? ImmU(insn_.Bits(20, 5)) : RegAt(insn_.Bits(20, 8), 0), ImmU(31)});
        const u32 limits = imm_bound ? ImmU(insn_.Bits(34, 13)) : RegAt(insn_.Bits(39, 8), 0);
        p_.specials.insert(0x00);
        const u32 self = Emit(Opcode::GetSpecial, Type::U32, {}, 0x00);
        const u32 mask = U(Opcode::And, {U(Opcode::ShrU, {limits, ImmU(8)}), ImmU(31)}), rest = U(Opcode::Xor, {mask, ImmU(31)});
        const u32 first = U(Opcode::And, {self, mask});
        const u32 last = U(Opcode::Or, {first, U(Opcode::And, {limits, rest})});
        u32 lane = 0, inside = 0;
        switch (mode) {
        case 0: lane = U(Opcode::Or, {first, U(Opcode::And, {pick, rest})}); break;
        case 1: lane = U(Opcode::IAdd, {self, U(Opcode::INeg, {pick})}); break;
        case 2: lane = U(Opcode::IAdd, {self, pick}); break;
        default: lane = U(Opcode::Xor, {self, pick}); break;
        }
        inside = mode == 1 ? Cmp(I_Ge | kIcmpSigned, lane, first) : Cmp(I_Le, lane, last);
        const u32 v = Emit(Opcode::Shuffle, Type::U32, {value, Sel(inside, lane, self)}, 0);
        SetPred(pd, inside);
        SetReg(rd, v);
        return true;
    }
    bool Fswzadd() {
        if (!RejectBit(47, "condition-code write") || !RoundingDefault(39)) return false;
        if (insn_.Bits(44, 2) == 2) return Unsupported("FSWZADD .FMZ");
        Ftz(44);
        const u32 ra = insn_.Bits(8, 8), rb = insn_.Bits(20, 8), op = insn_.Bits(28, 8);
        auto it = shfl_.find(ra);
        const u32 lane = it == shfl_.end() || it->second.first != rb ? 0 : it->second.second;
        if (!((lane == 1 && op == 0x99) || (lane == 2 && op == 0xa5))) {
            // any other: each thread of the quad has two bits of `op`: -a - b, a - b, b - a, -b (the lane's place in the
            // quad is its low two bits: subgroups hold whole quads)
            p_.specials.insert(0);
            const u32 at = U(Opcode::Shl, {U(Opcode::And, {Emit(Opcode::GetSpecial, Type::U32, {}, 0u), ImmU(3)}), ImmU(1)});
            const u32 what = U(Opcode::And, {U(Opcode::ShrU, {ImmU(op), at}), ImmU(3)});
            const u32 a = F(Reg(ra)), b = F(Reg(rb));
            const u32 na = Emit(Opcode::FNeg, Type::F32, {a}), nb = Emit(Opcode::FNeg, Type::F32, {b});
            const u32 x = Emit(Opcode::Select, Type::F32, {Cmp(I_Eq, what, ImmU(1)), a, Emit(Opcode::Select, Type::F32, {Cmp(I_Eq, what, ImmU(3)), ImmF(0), na})});
            const u32 y = Emit(Opcode::Select, Type::F32, {Cmp(I_Eq, what, ImmU(2)), b, nb});
            SetReg(insn_.Bits(0, 8), Emit(Opcode::FAdd, Type::F32, {x, y}));
            return true;
        }
        rro_read_ok_ = true;
        const u32 x = F(Reg(rb));
        rro_read_ok_ = false;
        SetReg(insn_.Bits(0, 8), Emit(Opcode::FDeriv, Type::F32, {x}, lane == 1 ? 0u : 1u));
        return true;
    }
    // IMAD: 32 x 32-bit multiply-add, low or (.HI) high half of the product
    bool Imad() {
        if (!NoCcNoX(49)) return false;
        if (insn_.Bit(50)) return Unsupported("IMAD .SAT");
        const bool sa = insn_.Bit(48), sb = insn_.Bit(53);
        const u32 a = Reg(insn_.ra), b = insn_.form == Form::RegCbuf ? Reg(insn_.rb) : SrcB(false), c = U(SrcC());
        u32 prod;
        if (insn_.Bit(54)) {
            if (sa != sb) return Unsupported("IMAD .HI of mixed signedness");
            prod = Emit(Opcode::IMulHi, Type::U32, {a, b}, sa ? 1u : 0u);
        } else {
            prod = Emit(Opcode::IMul, Type::U32, {a, b});
        }
        SetReg(insn_.rd, Emit(Opcode::IAdd, Type::U32, {prod, c}));
        return true;
    }


    // ---- shared memory (LDS, STS, ATOMS; compute) -----------------------------------------------
    // The thread block's memory, the size the launch declares, zero at the start (the hardware
    // leaves it undefined). LDS/STS: size 48..50 and address ra + 24-bit signed offset at bit 20,
    // as LDL/STL; ATOMS: operation 52..55, type 28..30, value rb, address ra + 22-bit signed offset
    // at bit 30 in words (nouveau's GM107 emitter, as copied in UAM: facts only). Outside the
    // declared size: reads 0, writes dropped.
    bool SharedCommon() {
        if (hdr_) return Unsupported("shared memory outside a compute program");
        if (shared_bytes_ == 0) return Unsupported("shared memory access in a launch that declares none");
        p_.shared_bytes = shared_bytes_;
        return true;
    }
    bool Lds() {
        if (!SharedCommon()) return false;
        const u32 size = insn_.Bits(48, 3);
        if (size == 7) return Unsupported("LDS size 7");
        const u32 addr = LocalAddress();
        if (size < 4) { SetReg(insn_.rd, SmallLoad(Emit(Opcode::LoadShared, Type::U32, {addr}), addr, size >= 2, size % 2)); return true; }
        const u32 n = size == 4 ? 1 : size == 5 ? 2 : 4;
        if (n > 1 && insn_.rd != 255 && insn_.rd % n) return Unsupported("LDS to a misaligned register");
        std::vector<u32> v;
        for (u32 k = 0; k < n; ++k) v.push_back(Emit(Opcode::LoadShared, Type::U32, {k ? Emit(Opcode::IAdd, Type::U32, {addr, ImmU(4 * k)}) : addr}));
        for (u32 k = 0; k < n; ++k) SetReg(insn_.rd == 255 ? 255 : insn_.rd + k, v[k]);
        return true;
    }
    bool Sts() {
        if (!SharedCommon()) return false;
        const u32 size = insn_.Bits(48, 3);
        if (size == 7) return Unsupported("STS size 7");
        const u32 addr = LocalAddress();
        if (size < 4) {
            const SmallStore p = Small(addr, Reg(insn_.rd), size >= 2);
            Effect(Opcode::SharedAtomic, Type::U32, {addr, p.keep}, AtomAnd);
            Effect(Opcode::SharedAtomic, Type::U32, {addr, p.bits}, AtomOr);
            return true;
        }
        const u32 n = size == 4 ? 1 : size == 5 ? 2 : 4, rs = insn_.rd;
        if (n > 1 && rs != 255 && rs % n) return Unsupported("STS from a misaligned register");
        for (u32 k = 0; k < n; ++k)
            Effect(Opcode::StoreShared, Type::Void, {k ? Emit(Opcode::IAdd, Type::U32, {addr, ImmU(4 * k)}) : addr, rs == 255 ? ImmU(0) : Reg(rs + k)});
        return true;
    }
    bool Atoms() {
        if (!SharedCommon()) return false;
        const u32 op = insn_.Bits(52, 4), type = insn_.Bits(28, 2); // (nouveau writes 3 bits; bit 30 is the offset's lowest, as envydis decodes it)
        if (type > 1) return Unsupported("ATOMS on 64 bits");
        u32 aop;
        switch (op) {
        case 0: aop = AtomAdd; break;
        case 1: aop = type ? AtomSMin : AtomUMin; break;
        case 2: aop = type ? AtomSMax : AtomUMax; break;
        case 5: aop = AtomAnd; break;
        case 6: aop = AtomOr; break;
        case 7: aop = AtomXor; break;
        case 8: aop = AtomExch; break;
        case 3: aop = AtomInc; break;
        case 4: aop = AtomDec; break;
        default: return Unsupported("ATOMS operation " + std::to_string(op));
        }
        const u32 off = static_cast<u32>(static_cast<i32>(insn_.Bits(30, 22) << 10) >> 10) * 4;
        u32 addr = ImmU(off);
        if (insn_.ra != 255) addr = Emit(Opcode::IAdd, Type::U32, {Reg(insn_.ra), addr});
        const u32 rb = insn_.Bits(20, 8); // the value register (the decoder's rb is set for other forms)
        const u32 old = Effect(Opcode::SharedAtomic, Type::U32, {addr, rb == 255 ? ImmU(0) : Reg(rb)}, aop);
        SetReg(insn_.rd, old);
        return true;
    }

    bool AtomsCompareSwap() {
        if (!SharedCommon()) return false;
        if (insn_.Bit(52)) return Unsupported("a 64-bit compare-and-swap");
        if (insn_.Bits(53, 2) == 3) return Unsupported("mode 3"); // CAST, CAST.SPIN, CAS: each one compare-and-swap here
        const u32 off = static_cast<u32>(static_cast<i32>(insn_.Bits(30, 22) << 10) >> 10) * 4, rb = insn_.Bits(20, 8);
        u32 addr = ImmU(off);
        if (insn_.ra != 255) addr = U(Opcode::IAdd, {Reg(insn_.ra), addr});
        SetReg(insn_.rd, Effect(Opcode::SharedAtomic, Type::U32, {addr, Reg(rb), Reg(rb == 255 ? 255 : rb + 1)}, AtomCas));
        return true;
    }

    // ---- local memory (LDL, STL) and special registers (S2R) ------------------------------------
    // Local memory: per thread, the size the header (or compute launch) declares, zero at the start
    // (the hardware leaves it undefined). Address: register + signed 24-bit offset; 32-bit words;
    // 8- and 16-bit accesses within the word; 64- and 128-bit as consecutive words. Accesses outside
    // the declared size read 0 and are dropped (the hardware's behaviour there is not defined).
    std::optional<u32> address_; // the next local or shared access's, when insn_ does not say it
    u32 LocalAddress() {
        if (address_) return *address_;
        const u32 off = static_cast<u32>(static_cast<i32>(insn_.Bits(20, 24) << 8) >> 8);
        u32 a = ImmU(off);
        if (insn_.ra != 255) a = Emit(Opcode::IAdd, Type::U32, {Reg(insn_.ra), a});
        return a;
    }
    bool LocalCommon() {
        if (local_bytes_ == 0) p_.notes.push_back("local memory used at " + Hex(offset_) + " by a program that declares none: reads as 0"); // (games do this)
        p_.local_bytes = std::max(local_bytes_, 4u);
        return true;
    }
    bool Ldl() {
        if (!LocalCommon()) return false;
        const u32 size = insn_.Bits(48, 3);
        if (size == 7) return Unsupported("LDL size 7");
        const u32 addr = LocalAddress();
        auto word = [&](u32 a) { return Emit(Opcode::LoadLocal, Type::U32, {a}); };
        if (size >= 4) {
            const u32 n = size == 4 ? 1 : size == 5 ? 2 : 4;
            if (n > 1 && insn_.rd != 255 && insn_.rd % n) return Unsupported("LDL of " + std::to_string(32 * n) + " bits to a misaligned register");
            std::vector<u32> v;
            for (u32 k = 0; k < n; ++k) v.push_back(word(k ? Emit(Opcode::IAdd, Type::U32, {addr, ImmU(4 * k)}) : addr));
            for (u32 k = 0; k < n; ++k) SetReg(insn_.rd == 255 ? 255 : insn_.rd + k, v[k]);
            return true;
        }
        const bool half = size >= 2, sign = size % 2;
        const u32 w = word(addr);
        const u32 sh = Emit(Opcode::Shl, Type::U32, {Emit(Opcode::And, Type::U32, {addr, ImmU(half ? 2u : 3u)}), ImmU(3)});
        const u32 up = Emit(Opcode::Shl, Type::U32, {w, Emit(Opcode::IAdd, Type::U32, {ImmU(half ? 16u : 24u), Emit(Opcode::INeg, Type::U32, {sh})})});
        SetReg(insn_.rd, Emit(sign ? Opcode::ShrS : Opcode::ShrU, Type::U32, {up, ImmU(half ? 16u : 24u)}));
        return true;
    }
    bool Stl() {
        if (!LocalCommon()) return false;
        const u32 size = insn_.Bits(48, 3);
        if (size == 7) return Unsupported("STL size 7");
        const u32 addr = LocalAddress();
        const u32 rs = insn_.rd;
        if (size >= 4) {
            const u32 n = size == 4 ? 1 : size == 5 ? 2 : 4;
            if (n > 1 && rs != 255 && rs % n) return Unsupported("STL from a misaligned register");
            for (u32 k = 0; k < n; ++k) {
                const u32 a = k ? Emit(Opcode::IAdd, Type::U32, {addr, ImmU(4 * k)}) : addr;
                Effect(Opcode::StoreLocal, Type::Void, {a, rs == 255 ? ImmU(0) : Reg(rs + k)});
            }
            return true;
        }
        // 8 or 16 bits: read the word, replace the bytes, write it back
        const bool half = size >= 2;
        const u32 w = Emit(Opcode::LoadLocal, Type::U32, {addr});
        const u32 sh = Emit(Opcode::Shl, Type::U32, {Emit(Opcode::And, Type::U32, {addr, ImmU(half ? 2u : 3u)}), ImmU(3)});
        const u32 mask = Emit(Opcode::Shl, Type::U32, {ImmU(half ? 0xFFFFu : 0xFFu), sh});
        const u32 val = Emit(Opcode::Shl, Type::U32, {Emit(Opcode::And, Type::U32, {Reg(rs), ImmU(half ? 0xFFFFu : 0xFFu)}), sh});
        const u32 merged = Emit(Opcode::Or, Type::U32, {Emit(Opcode::And, Type::U32, {w, Emit(Opcode::Not, Type::U32, {mask})}), val});
        Effect(Opcode::StoreLocal, Type::Void, {addr, merged});
        return true;
    }
    u32 SpecialOf(u32 sr) { p_.specials.insert(sr); return Emit(Opcode::GetSpecial, Type::U32, {}, sr); }
    bool S2r() {
        const u32 sr = insn_.Bits(20, 8);
        const bool compute = !hdr_ || hdr_->mesh != ShaderHeader::Mesh::No;
        if (hdr_ && compute && sr == 0x11) { SetReg(insn_.rd, SpecialOf(0)); return true; } // (the thread's number)
        if ((sr >= 0x21 && sr <= 0x23) || (sr >= 0x25 && sr <= 0x27)) {
            if (!compute) return Unsupported("thread or block index outside a compute program");
        } else if (sr == 0x12) {
            if (compute) return Unsupported("Y direction in a compute program");
        } else if (sr == 0x11 && (Stage() == ShaderType::Geometry || Stage() == ShaderType::TessellationInit)) {
        } else if (sr == 0x1d && (Stage() == ShaderType::Geometry || Tess())) {
            // Invocation info: the number of the primitive's vertices is in bits 23:16 (compilers bound the index of a vertex
            // with it, and compute ISBERD's operand as (info & 0xff) * (that number) + index). The low bits read as 0, as NEXUS
            // models a vertex's handle as its index. (Where the number is: a fact taken from the Lichii engine.)
        } else if (sr == 0x00 && Stage() == ShaderType::Tessellation && !compute) {
            // nouveau reads the tessellation coordinate as an output attribute with the lane id as
            // its vertex: only that use is allowed (the value itself is not modelled)
            SetReg(insn_.rd, ImmU(0));
            if (insn_.rd != 255) laneid_.insert(insn_.rd);
            return true;
        } else if (sr == 0x00 || (sr >= 0x38 && sr <= 0x3c)) { // over the device's subgroup, as VOTE
        } else if (sr == 0x13 && IsPixel()) {
        } else if (sr == 0x20 && compute) { // x 15:0, y 25:16, z 31:26
            for (u32 r : {0x21u, 0x22u, 0x23u}) p_.specials.insert(r);
            auto sp = [&](u32 r) { return Emit(Opcode::GetSpecial, Type::U32, {}, r); };
            const u32 yz = U(Opcode::Or, {U(Opcode::Shl, {sp(0x22), ImmU(16)}), U(Opcode::Shl, {sp(0x23), ImmU(26)})});
            SetReg(insn_.rd, U(Opcode::Or, {sp(0x21), yz}));
            return true;
        } else {
            // the others (clocks, counters, what the hardware's scheduler knows) read as 0
            p_.notes.push_back("S2R at " + Hex(offset_) + ": special register " + Hex(sr) + " read as 0");
            SetReg(insn_.rd, ImmU(0));
            return true;
        }
        p_.specials.insert(sr);
        SetReg(insn_.rd, Emit(Opcode::GetSpecial, Type::U32, {}, sr));
        return true;
    }


    // PIXLD: what the rasteriser knows of the pixel. MY_INDEX (5): the sample this invocation runs
    // for; COVMASK (1): the samples the primitive covers. The operand is an immediate 0 as nouveau
    // emits it. The others (sample count, positions) are refused.
    bool Pixld() {
        if (!IsPixel()) return Unsupported("PIXLD outside a pixel shader");
        const u32 what = insn_.Bits(31, 3);
        if (what != 1 && what != 5) {
            static const char* const names[8] = {"COUNT", "COVMASK", "COVERED", "OFFSET", "CENTROID_OFFSET", "MY_INDEX", "6", "7"};
            return Unsupported(std::string("PIXLD ") + names[what]);
        }
        if (insn_.Bits(8, 8) != 255 || insn_.Bits(20, 8)) return Unsupported("PIXLD with an operand");
        const u32 sr = what == 5 ? kSpecialSampleId : kSpecialCoverageMask;
        p_.specials.insert(sr);
        SetReg(insn_.rd, Emit(Opcode::GetSpecial, Type::U32, {}, sr));
        return true;
    }

    // ---- half-precision pairs (HADD2, HMUL2, HFMA2) -------------------------------------------
    // A register holds two halves: lane 0 in bits 15:0, lane 1 in bits 31:16. Operand selections
    // (envydis's names): both lanes as they are, F32, H0_H0 (the low half in both lanes), H1_H1.
    // Result modes: both lanes, F32 (lane 0 widened to a float), MRG_H0 / MRG_H1 (one half written,
    // the other kept). Each lane is computed in single precision and rounded once to half (nearest
    // even): exact for add and multiply; FMA may round twice (docs). F32 operands, immediates and
    // FMZ are refused. These meanings are from the instruction descriptions (envydis's tables), not
    // confirmed on hardware.
    bool HalfOperand(u32 v, u32 sel, bool neg, bool abs, u32 out[2]) {
        for (u32 k = 0; k < 2; ++k) {
            if (sel == 1) { out[k] = FMod(v, abs, neg); continue; } // .F32: one 32-bit float for both lanes
            const u32 lane = sel == 0 ? k : sel == 2 ? 0 : 1;
            out[k] = FMod(Emit(Opcode::HalfToF32, Type::F32, {v}, lane), abs, neg);
        }
        return true;
    }
    // The two halves of an immediate: nine bits each (the top of the half below its sign), the low lane's in
    // bits 20..28 with its sign in 29, the high lane's in 30..38 with its sign in 56 (inferred from the
    // field order in envydis); the _32I forms have both in full, 20..35 and 36..51.
    void HalfImmediate(u32 out[2]) {
        const u32 lo = insn_.Bits(20, 9) << 6 | insn_.Bits(29, 1) << 15, hi = insn_.Bits(30, 9) << 6 | insn_.Bits(56, 1) << 15;
        out[0] = Emit(Opcode::HalfToF32, Type::F32, {ImmU(lo | hi << 16)}, 0);
        out[1] = Emit(Opcode::HalfToF32, Type::F32, {ImmU(lo | hi << 16)}, 1);
    }
    bool Half32i(u32 what) { // 0 HADD2_32I, 1 HMUL2_32I, 2 HFMA2_32I (the addend is the destination)
        u32 a[2], b[2], c[2];
        if (!HalfFlush(what ? insn_.Bits(55, 2) : insn_.Bits(55, 1), what != 0)) return false;
        if (!HalfOperand(Reg(insn_.ra), insn_.Bits(53, 2), what == 0 && insn_.Bit(56), false, a)) return false;
        if (!HalfOperand(ImmU(static_cast<u32>(insn_.raw >> 20)), 0, false, false, b)) return false;
        u32 r[2];
        if (what == 2 && !HalfOperand(Reg(insn_.rd), 0, insn_.Bit(52), false, c)) return false;
        for (u32 k = 0; k < 2; ++k)
            r[k] = what == 2 ? Emit(Opcode::FFma, Type::F32, {a[k], b[k], c[k]}) : Emit(what ? Opcode::FMul : Opcode::FAdd, Type::F32, {a[k], b[k]});
        HalfResult(r, 0, what != 2 && insn_.Bit(52));
        return true;
    }
    // HSET2, HSETP2: a comparison for each lane. HSET2 combines each with a predicate: 0xFFFF or (.BF) 1.0
    // in its half. HSETP2 writes the low lane's to one predicate and the high lane's to the other; .H_AND:
    // both lanes' conjunction, and its negation.
    bool Hset2(bool to_predicates) {
        const u32 top = static_cast<u32>(insn_.raw >> 48);
        const bool reg = (top & 0xFF00) == 0x5D00, cb = !reg && (top & 0x80);
        const u32 cond = insn_.Bits(reg ? 35 : 49, 4), bop = insn_.Bits(45, 2);
        if (bop == 3) return Unsupported("combining operation 3");
        const bool flag = insn_.Bit(reg ? 49 : 53); // .BF or .H_AND
        const bool ftz = insn_.Bit(to_predicates ? 6 : reg ? 50 : 54);
        if (!HalfFlush(ftz, false)) return false;
        u32 a[2], b[2], r[2];
        if (!HalfOperand(Reg(insn_.ra), insn_.Bits(47, 2), insn_.Bit(43), insn_.Bit(44), a)) return false;
        if (reg) { if (!HalfOperand(Reg(insn_.Bits(20, 8)), insn_.Bits(28, 2), insn_.Bit(31), insn_.Bit(30), b)) return false; }
        else if (cb) { if (!HalfOperand(Cbuf(insn_.Bits(34, 5), insn_.Bits(20, 14) * 4), 1, insn_.Bit(56), to_predicates && insn_.Bit(54), b)) return false; }
        else HalfImmediate(b);
        const u32 c = Pred(insn_.Bits(39, 3), insn_.Bit(42));
        for (u32 k = 0; k < 2; ++k) r[k] = Emit(Opcode::FCmp, Type::U1, {a[k], b[k]}, cond);
        if (to_predicates) {
            u32 p = Logic(bop, r[0], c), q = Logic(bop, r[1], c);
            if (flag) { p = Emit(Opcode::LAnd, Type::U1, {p, q}); q = Emit(Opcode::LNot, Type::U1, {p}); }
            SetPred(insn_.Bits(3, 3), p);
            SetPred(insn_.Bits(0, 3), q);
            return true;
        }
        const u32 yes = flag ? 0x3C00u : 0xFFFFu;
        SetReg(insn_.rd, U(Opcode::Or, {Emit(Opcode::Select, Type::U32, {Logic(bop, r[0], c), ImmU(yes), ImmU(0)}),
                                        Emit(Opcode::Select, Type::U32, {Logic(bop, r[1], c), ImmU(yes << 16), ImmU(0)})}));
        return true;
    }
    void HalfResult(const u32 r[2], u32 mode, bool sat) {
        u32 h[2];
        for (u32 k = 0; k < 2; ++k) h[k] = Emit(Opcode::F32ToHalf, Type::U32, {Sat(r[k], sat)});
        u32 out;
        switch (mode) {
        case 0: out = Emit(Opcode::Or, Type::U32, {h[0], Emit(Opcode::Shl, Type::U32, {h[1], ImmU(16)})}); break;
        case 1: out = U(Emit(Opcode::HalfToF32, Type::F32, {h[0]}, 0)); break;
        case 2: out = Emit(Opcode::Or, Type::U32, {Emit(Opcode::And, Type::U32, {Emit(Opcode::GetReg, Type::U32, {}, insn_.rd), ImmU(0xFFFF0000u)}), h[0]}); break;
        default: out = Emit(Opcode::Or, Type::U32, {Emit(Opcode::And, Type::U32, {Emit(Opcode::GetReg, Type::U32, {}, insn_.rd), ImmU(0xFFFFu)}),
                                                     Emit(Opcode::Shl, Type::U32, {h[1], ImmU(16)})}); break;
        }
        if (insn_.rd != 255) p_.regs_used[insn_.rd] = true;
        SetReg(insn_.rd, out);
    }
    bool HalfFlush(u32 mode_bits, bool fmz_possible) {
        fmz_ = fmz_possible && mode_bits == 2; // zero times anything is zero
        if (mode_bits == 1) p_.notes.push_back(std::string(Name()) + " at " + Hex(offset_) + ": flush-to-zero not applied (half denormals kept)");
        return true;
    }
    bool Hadd2() {
        const u32 top = static_cast<u32>(insn_.raw >> 48);
        u32 a[2], b[2];
        bool sat;
        if ((top & 0xFFF8) == 0x5D10) { // register
            if (!HalfFlush(insn_.Bit(39), false)) return false;
            if (!HalfOperand(Reg(insn_.ra), insn_.Bits(47, 2), insn_.Bit(43), insn_.Bit(44), a)) return false;
            if (!HalfOperand(Reg(insn_.Bits(20, 8)), insn_.Bits(28, 2), insn_.Bit(31), insn_.Bit(30), b)) return false;
            sat = insn_.Bit(32);
        } else if ((top & 0xFE80) == 0x7A80) { // constant buffer (both lanes)
            if (!HalfFlush(insn_.Bit(39), false)) return false;
            if (!HalfOperand(Reg(insn_.ra), insn_.Bits(47, 2), insn_.Bit(43), insn_.Bit(44), a)) return false;
            if (!HalfOperand(Cbuf(insn_.Bits(34, 5), insn_.Bits(20, 14) * 4), 1, insn_.Bit(56), insn_.Bit(54), b)) return false;
            sat = insn_.Bit(52);
        } else {
            if (!HalfFlush(insn_.Bit(39), false) || !HalfOperand(Reg(insn_.ra), insn_.Bits(47, 2), insn_.Bit(43), insn_.Bit(44), a)) return false;
            HalfImmediate(b);
            sat = insn_.Bit(52);
        }
        const u32 r[2] = {Emit(Opcode::FAdd, Type::F32, {a[0], b[0]}), Emit(Opcode::FAdd, Type::F32, {a[1], b[1]})};
        HalfResult(r, insn_.Bits(49, 2), sat);
        return true;
    }
    bool Hmul2() {
        const u32 top = static_cast<u32>(insn_.raw >> 48);
        u32 a[2], b[2];
        bool sat;
        if (!HalfFlush(insn_.Bits(39, 2), true)) return false;
        if ((top & 0xFFF8) == 0x5D08) {
            if (!HalfOperand(Reg(insn_.ra), insn_.Bits(47, 2), false, insn_.Bit(44), a)) return false;
            if (!HalfOperand(Reg(insn_.Bits(20, 8)), insn_.Bits(28, 2), insn_.Bit(31), insn_.Bit(30), b)) return false;
            sat = insn_.Bit(32);
        } else if ((top & 0xFE80) == 0x7880) {
            if (!HalfOperand(Reg(insn_.ra), insn_.Bits(47, 2), insn_.Bit(43), insn_.Bit(44), a)) return false;
            if (!HalfOperand(Cbuf(insn_.Bits(34, 5), insn_.Bits(20, 14) * 4), 1, false, insn_.Bit(54), b)) return false;
            sat = insn_.Bit(52);
        } else {
            if (!HalfOperand(Reg(insn_.ra), insn_.Bits(47, 2), insn_.Bit(43), insn_.Bit(44), a)) return false;
            HalfImmediate(b);
            sat = insn_.Bit(52);
        }
        const auto mul = [&](u32 k) { const u32 p = Emit(Opcode::FMul, Type::F32, {a[k], b[k]}); return fmz_ ? Emit(Opcode::Select, Type::F32, {ZeroOperand(a[k], b[k]), ImmF(0), p}) : p; };
        const u32 r[2] = {mul(0), mul(1)};
        HalfResult(r, insn_.Bits(49, 2), sat);
        return true;
    }
    bool Hfma2() {
        const u32 top = static_cast<u32>(insn_.raw >> 48);
        u32 a[2], b[2], c[2];
        bool sat;
        if ((top & 0xFFF8) == 0x5D00) {
            if (!HalfFlush(insn_.Bits(37, 2), true)) return false;
            if (!HalfOperand(Reg(insn_.ra), insn_.Bits(47, 2), false, false, a)) return false;
            if (!HalfOperand(Reg(insn_.Bits(20, 8)), insn_.Bits(28, 2), insn_.Bit(31), false, b)) return false;
            if (!HalfOperand(Reg(insn_.Bits(39, 8)), insn_.Bits(35, 2), insn_.Bit(30), false, c)) return false;
            sat = insn_.Bit(32);
        } else if ((top & 0xF880) == 0x7080) { // b from the constant buffer
            if (!HalfFlush(insn_.Bits(57, 2), true)) return false;
            if (!HalfOperand(Reg(insn_.ra), insn_.Bits(47, 2), false, false, a)) return false;
            if (!HalfOperand(Cbuf(insn_.Bits(34, 5), insn_.Bits(20, 14) * 4), 1, insn_.Bit(56), false, b)) return false;
            if (!HalfOperand(Reg(insn_.Bits(39, 8)), insn_.Bits(53, 2), insn_.Bit(51), false, c)) return false;
            sat = insn_.Bit(52);
        } else if ((top & 0xF880) == 0x6080) { // c from the constant buffer
            if (!HalfFlush(insn_.Bits(57, 2), true)) return false;
            if (!HalfOperand(Reg(insn_.ra), insn_.Bits(47, 2), false, false, a)) return false;
            if (!HalfOperand(Reg(insn_.Bits(39, 8)), insn_.Bits(53, 2), insn_.Bit(56), false, b)) return false;
            if (!HalfOperand(Cbuf(insn_.Bits(34, 5), insn_.Bits(20, 14) * 4), 1, insn_.Bit(51), false, c)) return false;
            sat = insn_.Bit(52);
        } else {
            if (!HalfFlush(insn_.Bits(57, 2), true)) return false;
            if (!HalfOperand(Reg(insn_.ra), insn_.Bits(47, 2), false, false, a)) return false;
            HalfImmediate(b);
            if (!HalfOperand(Reg(insn_.Bits(39, 8)), insn_.Bits(53, 2), insn_.Bit(51), false, c)) return false;
            sat = insn_.Bit(52);
        }
        const auto fma = [&](u32 k) { const u32 p = Emit(Opcode::FFma, Type::F32, {a[k], b[k], c[k]}); return fmz_ ? Emit(Opcode::Select, Type::F32, {ZeroOperand(a[k], b[k]), c[k], p}) : p; };
        const u32 r[2] = {fma(0), fma(1)};
        HalfResult(r, insn_.Bits(49, 2), sat);
        return true;
    }


    // ---- geometry: ISBERD (vertex handle) and OUT (emit, cut) ----------------------------------
    bool Isberd() {
        if (Stage() != ShaderType::Geometry && !Tess()) return Unsupported("ISBERD outside a geometry or tessellation shader");
        if (insn_.Bits(31, 17)) return Unsupported("ISBERD with a mode, skew or size");
        SetReg(insn_.rd, Reg(insn_.ra)); // the handle of vertex index ra: modelled as the index
        return true;
    }
    bool Out() {
        if (Stage() != ShaderType::Geometry) return Unsupported("OUT outside a geometry shader");
        u32 stream;
        if (insn_.form == Form::Imm) stream = insn_.imm;
        else if (insn_.form == Form::Reg && insn_.rb == 255) stream = 0;
        else return Unsupported("OUT with a stream from a register or constant buffer");
        if (stream != 0) return Unsupported("geometry output stream " + std::to_string(stream));
        const u32 mode = insn_.Bits(39, 2); // 1 emit, 2 cut, 3 emit then cut
        if (mode == 0) return Unsupported("OUT mode 0");
        if (mode & 1) Effect(Opcode::EmitVertex, Type::Void, {}, stream);
        if (mode & 2) Effect(Opcode::EndPrimitive, Type::Void, {}, stream);
        SetReg(insn_.rd, Emit(Opcode::IAdd, Type::U32, {Reg(insn_.ra), ImmU(1)})); // the next handle
        return true;
    }


    bool Bar() {
        if (hdr_ && Stage() != ShaderType::TessellationInit) return Unsupported("BAR outside a tessellation control or compute shader");
        if (guard_) return Unsupported("predicated BAR");
        if (insn_.Bits(32, 8) != 0x80) return Unsupported("BAR other than SYNC");
        if (!insn_.Bit(43) || insn_.Bits(8, 8) > 15) return Unsupported("BAR with a barrier from a register"); // (every one is for all threads of the block: the number does not matter)
        if (insn_.Bit(44) ? insn_.Bits(20, 12) != 0 : insn_.Bits(20, 8) != 255) return Unsupported("BAR with a thread count");
        if (insn_.Bits(39, 3) != 7 || insn_.Bit(42)) return Unsupported("BAR with a predicate");
        Emit(Opcode::Barrier, Type::Void, {});
        return true;
    }


    // ---- global memory (LDG, STG, ATOM, RED) ---------------------------------------------------
    // The address is ra (32-bit, high word zero) or the pair ra, ra+1 (.E) plus a signed offset.
    std::pair<u32, u32> GlobalAddress(unsigned off_lo, unsigned off_bits, bool e) {
        const u32 off = static_cast<u32>(static_cast<i32>(insn_.Bits(off_lo, off_bits) << (32 - off_bits)) >> (32 - off_bits));
        const u32 ra = insn_.ra;
        const u32 lo0 = ra == 255 ? ImmU(0) : Reg(ra);
        const u32 hi0 = !e || ra == 255 ? ImmU(0) : Reg(ra + 1);
        const u32 lo = Emit(Opcode::IAdd, Type::U32, {lo0, ImmU(off)});
        const u32 carry = Emit(Opcode::Select, Type::U32, {Emit(Opcode::ICmp, Type::U1, {lo, lo0}, I_Lt), ImmU(1), ImmU(0)});
        const u32 hi = Emit(Opcode::IAdd, Type::U32, {Emit(Opcode::IAdd, Type::U32, {hi0, carry}), ImmU(static_cast<i32>(off) < 0 ? 0xFFFFFFFFu : 0u)});
        p_.uses_global = true;
        return {lo, hi};
    }
    std::pair<u32, u32> Offset4(std::pair<u32, u32> a, u32 k) { // a + 4k, as a 64-bit address
        if (!k) return a;
        const u32 lo = Emit(Opcode::IAdd, Type::U32, {a.first, ImmU(4 * k)});
        const u32 carry = Emit(Opcode::Select, Type::U32, {Emit(Opcode::ICmp, Type::U1, {lo, a.first}, I_Lt), ImmU(1), ImmU(0)});
        return {lo, Emit(Opcode::IAdd, Type::U32, {a.second, carry})};
    }
    bool Ldg() {
        if ((insn_.raw >> 48) != 0xEED0 && ((insn_.raw >> 48) & 0xFFF8) != 0xEED0) return Unsupported("this LDG form");
        if (insn_.ra != 255 && insn_.Bit(45) && insn_.ra % 2) return Unsupported("64-bit address in a misaligned register pair");
        const u32 size = insn_.Bits(48, 3);
        const auto a = GlobalAddress(20, 24, insn_.Bit(45));
        if (size >= 4) {
            const u32 n = size == 4 ? 1 : size == 5 ? 2 : 4; // 6 and 7 (.U.128: no alignment asked for): four words
            if (n > 1 && insn_.rd != 255 && insn_.rd % n) return Unsupported("LDG to a misaligned register");
            std::vector<u32> v;
            for (u32 k = 0; k < n; ++k) { const auto ak = Offset4(a, k); v.push_back(Emit(Opcode::GlobalLoad, Type::U32, {ak.first, ak.second}, size >= 6)); } // (1: any place, so that the words can be in two pages)
            for (u32 k = 0; k < n; ++k) SetReg(insn_.rd == 255 ? 255 : insn_.rd + k, v[k]);
            return true;
        }
        const bool half = size >= 2, sign = size % 2;
        const u32 w = Emit(Opcode::GlobalLoad, Type::U32, {a.first, a.second});
        const u32 sh = Emit(Opcode::Shl, Type::U32, {Emit(Opcode::And, Type::U32, {a.first, ImmU(half ? 2u : 3u)}), ImmU(3)});
        const u32 up = Emit(Opcode::Shl, Type::U32, {w, Emit(Opcode::IAdd, Type::U32, {ImmU(half ? 16u : 24u), Emit(Opcode::INeg, Type::U32, {sh})})});
        SetReg(insn_.rd, Emit(sign ? Opcode::ShrS : Opcode::ShrU, Type::U32, {up, ImmU(half ? 16u : 24u)}));
        return true;
    }
    // A value of 8 or 16 bits stored into its aligned word: the word's other bits, and the value in place.
    struct SmallStore { u32 keep, bits; };
    SmallStore Small(u32 addr, u32 value, bool half) {
        const u32 sh = U(Opcode::Shl, {U(Opcode::And, {addr, ImmU(half ? 2u : 3u)}), ImmU(3)}), all = ImmU(half ? 0xFFFFu : 0xFFu);
        return {U(Opcode::Not, {U(Opcode::Shl, {all, sh})}), U(Opcode::Shl, {U(Opcode::And, {value, all}), sh})};
    }
    u32 SmallLoad(u32 word, u32 addr, bool half, bool sign) {
        const u32 sh = U(Opcode::Shl, {U(Opcode::And, {addr, ImmU(half ? 2u : 3u)}), ImmU(3)});
        const u32 up = U(Opcode::Shl, {word, U(Opcode::IAdd, {ImmU(half ? 16u : 24u), U(Opcode::INeg, {sh})})});
        return U(sign ? Opcode::ShrS : Opcode::ShrU, {up, ImmU(half ? 16u : 24u)});
    }
    bool Stg() {
        if (insn_.ra != 255 && insn_.Bit(45) && insn_.ra % 2) return Unsupported("64-bit address in a misaligned register pair");
        const u32 size = insn_.Bits(48, 3);
        if (size == 7) return Unsupported("STG size 7");
        const auto a = GlobalAddress(20, 24, insn_.Bit(45));
        if (size < 4) { // 8 or 16 bits: cleared, then set, by two atomics, so that neighbours other threads write are kept
            const SmallStore p = Small(a.first, Reg(insn_.rd), size >= 2);
            Effect(Opcode::GlobalAtomic, Type::U32, {a.first, a.second, p.keep}, AtomAnd);
            Effect(Opcode::GlobalAtomic, Type::U32, {a.first, a.second, p.bits}, AtomOr);
            return true;
        }
        const u32 n = size == 4 ? 1 : size == 5 ? 2 : 4, rs = insn_.rd;
        if (n > 1 && rs != 255 && rs % n) return Unsupported("STG from a misaligned register");
        for (u32 k = 0; k < n; ++k) {
            const auto ak = Offset4(a, k);
            Effect(Opcode::GlobalStore, Type::Void, {ak.first, ak.second, rs == 255 ? ImmU(0) : Reg(rs + k)});
        }
        return true;
    }
    bool AtomOp(u32 op, u32 size, u32& out) {
        // op: 0 add, 1 min, 2 max, 3 inc, 4 dec, 5 and, 6 or, 7 xor, 8 exch; size: 0 u32, 1 s32
        if (size == 3 && op == 0) { out = AtomFAdd; return true; } // F32, .FTZ.RN: denormals are kept here
        if (size > 1) return Unsupported("atomic of size " + std::to_string(size) + " (64-bit, float or 128-bit)");
        switch (op) {
        case 3: out = AtomInc; return true;
        case 4: out = AtomDec; return true;
        case 0: out = AtomAdd; return true;
        case 1: out = size ? AtomSMin : AtomUMin; return true;
        case 2: out = size ? AtomSMax : AtomUMax; return true;
        case 5: out = AtomAnd; return true;
        case 6: out = AtomOr; return true;
        case 7: out = AtomXor; return true;
        case 8: out = AtomExch; return true;
        default: return Unsupported("atomic operation " + std::to_string(op) + " (SAFEADD)");
        }
    }
    bool Atom() {
        if (insn_.ra != 255 && insn_.Bit(48) && insn_.ra % 2) return Unsupported("64-bit address in a misaligned register pair");
        u32 op;
        if (!AtomOp(insn_.Bits(52, 4), insn_.Bits(49, 3), op)) return false;
        const auto a = GlobalAddress(28, 20, insn_.Bit(48));
        const u32 old = Effect(Opcode::GlobalAtomic, Type::U32, {a.first, a.second, Reg(insn_.Bits(20, 8))}, op);
        SetReg(insn_.rd, old);
        return true;
    }
    // The comparand is the register in bits 27:20 and the new value the next one (nouveau's CAS pair).
    bool AtomCompareSwap() {
        if (insn_.Bit(49)) return Unsupported("a 64-bit compare-and-swap");
        if (insn_.ra != 255 && insn_.Bit(48) && insn_.ra % 2) return Unsupported("64-bit address in a misaligned register pair");
        const u32 rb = insn_.Bits(20, 8);
        const auto a = GlobalAddress(28, 20, insn_.Bit(48));
        SetReg(insn_.rd, Effect(Opcode::GlobalAtomic, Type::U32, {a.first, a.second, Reg(rb), Reg(rb == 255 ? 255 : rb + 1)}, AtomCas));
        return true;
    }
    bool Red() {
        if (insn_.ra != 255 && insn_.Bit(48) && insn_.ra % 2) return Unsupported("64-bit address in a misaligned register pair");
        u32 op;
        if (!AtomOp(insn_.Bits(23, 3), insn_.Bits(20, 3), op)) return false;
        const auto a = GlobalAddress(28, 20, insn_.Bit(48));
        Effect(Opcode::GlobalAtomic, Type::U32, {a.first, a.second, Reg(insn_.Bits(0, 8))}, op);
        return true;
    }

    bool Rro() {
        const u32 x = FMod(SrcB(true), insn_.Bit(49), insn_.Bit(45));
        SetReg(insn_.rd, x); // the value itself; only MUFU may read it (see Mufu)
        // .EX2 or .SINCOS. (Under a guard, as in a short "if", the register keeps its old value for the threads that do not take
        // it, and other instructions may read that.)
        if (insn_.rd != 255 && !guard_) rro_[insn_.rd] = insn_.Bit(39) ? 1 : 0;
        return true;
    }
    // XMAD: 16 x 16-bit multiply-add. a16 = a's low or high half (.H1), b16 likewise, each signed or
    // not; product, shifted left 16 with .PSL; plus c (whole, low half, high half, or .CBCC: c +
    // (b << 16)); .MRG puts b's low half into the result's high half.
    bool Xmad() {
        if (!RejectBit(47, "condition-code write")) return false;
        const u32 top = static_cast<u32>(insn_.raw >> 48);
        u32 b, c, mode, b_full;
        bool psl = false, mrg = false, h1b = false;
        if ((top & 0xFFC0) == 0x5B00) {          // register
            if (!RejectBit(38, "extended (.X)")) return false;
            b = Reg(insn_.Bits(20, 8)); c = Reg(insn_.Bits(39, 8)); mode = insn_.Bits(50, 3);
            psl = insn_.Bit(36); mrg = insn_.Bit(37); h1b = insn_.Bit(35);
        } else if ((top & 0xFEC0) == 0x3600) {   // 16-bit immediate
            if (!RejectBit(38, "extended (.X)")) return false;
            b = ImmU(insn_.Bits(20, 16)); c = Reg(insn_.Bits(39, 8)); mode = insn_.Bits(50, 3);
            psl = insn_.Bit(36); mrg = insn_.Bit(37);
        } else if ((top & 0xFE00) == 0x4E00) {   // constant buffer
            if (!RejectBit(54, "extended (.X)")) return false;
            b = Cbuf(insn_.Bits(34, 5), insn_.Bits(20, 14) * 4); c = Reg(insn_.Bits(39, 8)); mode = insn_.Bits(50, 2);
            psl = insn_.Bit(55); mrg = insn_.Bit(56); h1b = insn_.Bit(52);
        } else {                                  // register, constant buffer as c
            if (!RejectBit(54, "extended (.X)")) return false;
            b = Reg(insn_.Bits(39, 8)); c = Cbuf(insn_.Bits(34, 5), insn_.Bits(20, 14) * 4); mode = insn_.Bits(50, 2);
            h1b = insn_.Bit(52);
        }
        if (mode == 3) return Unsupported("XMAD .CSFU");
        if (mode > 4) return Unsupported("XMAD addend mode " + std::to_string(mode));
        b_full = b;
        auto half = [&](u32 v, bool hi, bool sign) {
            if (hi) return U(sign ? Opcode::ShrS : Opcode::ShrU, {v, ImmU(16)});
            return U(sign ? Opcode::ShrS : Opcode::ShrU, {U(Opcode::Shl, {v, ImmU(16)}), ImmU(16)});
        };
        const u32 a16 = half(Reg(insn_.ra), insn_.Bit(53), insn_.Bit(48));
        const u32 b16 = half(b, h1b, insn_.Bit(49));
        u32 prod = U(Opcode::IMul, {a16, b16});
        if (psl) prod = U(Opcode::Shl, {prod, ImmU(16)});
        u32 addend = c;
        if (mode == 1) addend = U(Opcode::And, {c, ImmU(0xFFFF)});
        if (mode == 2) addend = U(Opcode::ShrU, {c, ImmU(16)});
        if (mode == 4) addend = U(Opcode::IAdd, {c, U(Opcode::Shl, {b_full, ImmU(16)})});
        u32 r = U(Opcode::IAdd, {prod, addend});
        if (mrg) r = U(Opcode::Or, {U(Opcode::And, {r, ImmU(0xFFFF)}), U(Opcode::Shl, {b_full, ImmU(16)})});
        SetReg(insn_.rd, r);
        return true;
    }

    bool One() {
        switch (insn_.op) {
        case Op::NOP: case Op::SAM: case Op::RAM: return true;
        case Op::FADD: return Fadd();
        case Op::FADD32I: return Fadd32i();
        case Op::FMUL: return Fmul();
        case Op::FMUL32I: return Fmul32i();
        case Op::FFMA: return Ffma();
        case Op::FFMA32I: return Ffma32i();
        case Op::FMNMX: return Fmnmx();
        case Op::MUFU: return Mufu();
        case Op::DADD: return Dadd();
        case Op::DMUL: return Dmul();
        case Op::DFMA: return Dfma();
        case Op::DMNMX: return Dmnmx();
        case Op::DSET: return Dcmp(true);
        case Op::DSETP: return Dcmp(false);
        case Op::FSETP: return Fsetp();
        case Op::ISETP: return Isetp();
        case Op::IADD: return Iadd();
        case Op::IADD32I: return Iadd32i();
        case Op::MOV: return Mov();
        case Op::MOV32I: return Mov32i();
        case Op::SEL: return Sel();
        case Op::LOP32I: return Lop32i();
        case Op::RRO: return Rro();
        case Op::XMAD: return Xmad();
        case Op::SHL: return Shl();
        case Op::SHR: return Shr();
        case Op::LOP: return Lop();
        case Op::LOP3: return Lop3();
        case Op::ISCADD: return Iscadd();
        case Op::IMNMX: return Imnmx();
        case Op::BFE: return Bfe();
        case Op::BFI: return Bfi();
        case Op::POPC: return Popc();
        case Op::FLO: return Flo();
        case Op::I2F: return I2f();
        case Op::F2I: return F2i();
        case Op::I2I: return I2i();
        case Op::F2F: return F2f();
        case Op::FSET: return Fset();
        case Op::ISET: return Iset();
        case Op::PSETP: return Psetp();
        case Op::IADD3: return Iadd3();
        case Op::IMUL: case Op::IMUL32I: return Imul();
        case Op::IMAD32I: return Imad32i();
        case Op::IMADSP: return Imadsp();
        case Op::VADD: case Op::VABSDIFF: case Op::VMNMX: case Op::VSET: case Op::VSETP: case Op::VMAD: return Video();
        case Op::ISCADD32I: return Iscadd32i();
        case Op::LEA: case Op::LEA_HI: return Lea();
        case Op::SHF_L: case Op::SHF_R: return Shf();
        case Op::PRMT: return Prmt();
        case Op::ICMP: return SelectOnZero(false);
        case Op::FCMP: return SelectOnZero(true);
        case Op::FCHK: return Fchk();
        case Op::P2R: return P2r();
        case Op::R2P: return R2p();
        case Op::PSET: return Pset();
        case Op::CSET: return Cset(false);
        case Op::CSETP: return Cset(true);
        case Op::VOTE: return Vote();
        case Op::MEMBAR: return Membar();
        case Op::CCTL: case Op::CCTLL: case Op::CCTLT: return true; // cache control: memory is coherent
        case Op::DEPBAR: return true; // waits for outstanding loads: nothing to wait for in one thread
        case Op::ALD: return Ald();
        case Op::AST: return Ast();
        case Op::IPA: return Ipa();
        case Op::LDC: return Ldc();
        case Op::HADD2: return Hadd2();
        case Op::HSET2: return Hset2(false);
        case Op::HSETP2: return Hset2(true);
        case Op::HADD2_32I: return Half32i(0);
        case Op::HMUL2_32I: return Half32i(1);
        case Op::HFMA2_32I: return Half32i(2);
        case Op::AL2P: return Al2p();
        case Op::HMUL2: return Hmul2();
        case Op::HFMA2: return Hfma2();
        case Op::ISBERD: return Isberd();
        case Op::BAR: return Bar();
        case Op::OUT: return Out();
        case Op::SHFL: return Shfl();
        case Op::LDL: return Ldl();
        case Op::LDS: return Lds();
        case Op::STS: return Sts();
        case Op::ATOMS: return Atoms();
        case Op::ATOMS_CAS: return AtomsCompareSwap();
        case Op::ATOM_CAS: return AtomCompareSwap();
        case Op::LDG: return Ldg();
        case Op::STG: return Stg();
        case Op::ATOM: return Atom();
        case Op::RED: return Red();
        case Op::STL: return Stl();
        case Op::S2R: return S2r();
        case Op::PIXLD: return Pixld();
        case Op::FSWZADD: return Fswzadd();
        case Op::IMAD: return Imad();
        case Op::TEXS: return Texs();
        case Op::TLDS: return Tlds();
        case Op::TLD4S: return Tld4s();
        case Op::TEX: return Tex();
        case Op::TLD: return Tld();
        case Op::TLD4: return Tld4();
        case Op::TEX_B: return Bindless([this] { return Tex(); });
        case Op::TLD_B: return Bindless([this] { return Tld(); });
        case Op::TLD4_B: return Bindless([this] { return Tld4(); });
        case Op::TXD_B: return Bindless([this] { return Txd(); });
        case Op::TXQ_B: return Bindless([this] { return Txq(); });
        case Op::TMML: return Tmml();
        case Op::TMML_B: return Bindless([this] { return Tmml(); });
        case Op::TXQ: return Txq();
        case Op::SULD: return Suld();
        case Op::SUST: return Sust();
        case Op::SUATOM: return Suatom();
        case Op::SURED: return Sured();
        case Op::TXD: return Txd();
        default: return Unsupported("not translated yet");
        }
    }

    void Run(const Cfg& cfg, const CodeReader& read) {
        texture_pool = cfg.texture_pool;
        for (const shader::Block& b : cfg.blocks) {
            p_.blocks.push_back({});
            block_ = &p_.blocks.back();
            block_->begin = b.begin;
            block_->end = b.end_kind;
            block_->target = b.target;
            block_->fallthrough = b.fallthrough;
            block_->cases = b.cases;
            block_->has_fallthrough = b.has_fallthrough;
            const bool has_end_insn = b.end_kind != shader::Block::End::Fallthrough;
            rro_.clear();
            shfl_.clear();
            laneid_.clear();
            reg_value_.clear();
            for (size_t k = 0; k < b.insns.size(); ++k) {
                offset_ = b.insns[k];
                u64 w = 0;
                read(shader::CodeOffset(offset_), w);
                insn_ = Decode(w);
                if (insn_.pred == 7 && insn_.pred_not) continue; // never executes
                if (has_end_insn && k + 1 == b.insns.size()) break; // the block's end, below
                if (insn_.op == Op::SSY || insn_.op == Op::PBK || insn_.op == Op::PCNT) continue; // resolved by the control-flow analysis
                guard_.reset();
                if (insn_.pred != 7) guard_ = Pred(insn_.pred, insn_.pred_not);
                One();
            }
            guard_.reset();
            if ((b.end_kind == shader::Block::End::Kill || b.end_kind == shader::Block::End::CondKill) && hdr_ &&
                hdr_->shader_type != ShaderType::Pixel) {
                offset_ = b.insns.back();
                insn_ = Insn{};
                insn_.op = Op::KIL;
                Unsupported("KIL outside a pixel shader");
            }
            switch (b.end_kind) {
            case shader::Block::End::Switch: { // BRX: the table's word in ra, or (predicate false) an odd value, which no case has
                offset_ = b.insns.back();
                insn_ = Insn{};
                u64 w = 0;
                read(shader::CodeOffset(offset_), w);
                insn_ = Decode(w);
                u32 v = Reg(insn_.Bits(8, 8));
                if (b.has_fallthrough) {
                    u32 go = Pred(b.pred, b.pred_not), cc = 0;
                    if (b.cc != 0xF && CcTest(b.cc, cc)) go = Emit(Opcode::LAnd, Type::U1, {go, cc});
                    v = Emit(Opcode::Select, Type::U32, {go, v, ImmU(0x80000001u)});
                }
                block_->cond = v;
                break;
            }
            case shader::Block::End::CondJump: case shader::Block::End::CondExit: case shader::Block::End::CondKill:
                offset_ = b.insns.back();
                block_->cond = Pred(b.pred, b.pred_not);
                if (b.cc != 0xF) {
                    u32 w2 = 0;
                    if (CcTest(b.cc, w2)) block_->cond = Emit(Opcode::LAnd, Type::U1, {block_->cond, w2});
                }
                break;
            default: break;
            }
        }
        Finish();
    }

protected:
    const char* name_ = nullptr; // the instruction, when insn_ is not a Maxwell one
    bool desktop_gobs_ = false; // the order within GOBs that the Switch 2 has (gpu/block_linear.h)
    std::optional<ir::ImageUse> image_handle_; // the image of the next Image(), when insn_ does not say it
    const char* Name() const { return name_ ? name_ : OpName(insn_.op); }
    Program& p_;
    const ImageShapes& shapes_;
    const ShaderHeader* hdr_;
    ir::Block* block_ = nullptr;
    u32 offset_ = 0;
    Insn insn_;
    std::optional<u32> guard_;
    std::map<u32, u32> rro_; // registers holding an RRO result in this block: 0 .SINCOS, 1 .EX2
    bool rro_read_ok_ = false;
    bool fmz_ = false;
    bool texture_pool = false;
    std::set<u32> laneid_;     // tessellation evaluation: registers holding the lane id
    std::map<u32, u32> reg_value_; // register -> the constant last written to it in this block (unguarded)
    std::unordered_map<u32, u32> read_value_; // reads of such a register -> the constant
    u32 local_bytes_;          // local memory per thread (header, or the compute launch)
    u32 shared_bytes_;         // compute: shared memory per thread block (the launch)
    // SHFL.BFLY results in this block awaiting their FSWZADD: register -> (source register, lane xor)
    std::map<u32, std::pair<u32, u32>> shfl_;
};

} // namespace
} // namespace nexus::gpu::shader
