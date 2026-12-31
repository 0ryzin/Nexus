// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Ampere to IR translation (ampere.h). Original NEXUS code.
//
// Operands: a register in bits 31:24 (A), a second operand in 63:32 (register, uniform register, immediate or constant
// buffer, by bits 11:9) and a register in 71:64; for the forms 2, 3 and 7 the operand in 63:32 is the third source and
// the register in 71:64 the second. What NAK or the Lichii engine says of a modifier is translated; any other is refused.
#include "gpu/shader/ampere.h"
#include "gpu/shader/translator.h"

namespace nexus::gpu::shader {
namespace {

const char* AmpereName(u32 op) {
    static const std::map<u32, const char*> low = {
        {0x02, "MOV"}, {0x03, "P2R"}, {0x04, "R2P"}, {0x05, "CS2R"}, {0x06, "VOTE"}, {0x07, "SEL"}, {0x08, "FSEL"}, {0x09, "FMNMX"}, {0x0A, "FSET"}, {0x0B, "FSETP"}, {0x0C, "ISETP"}, {0x0D, "CSMTEST"},
        {0x10, "IADD3"}, {0x11, "LEA"}, {0x12, "LOP3"}, {0x13, "IABS"}, {0x16, "PRMT"}, {0x17, "IMNMX"}, {0x19, "SHF"}, {0x1A, "SGXT"}, {0x1B, "BMSK"}, {0x1C, "PLOP3"},
        {0x20, "FMUL"}, {0x21, "FADD"}, {0x22, "FSWZADD"}, {0x23, "FFMA"}, {0x24, "IMAD"}, {0x25, "IMAD.WIDE"}, {0x26, "IDP4"}, {0x27, "IMAD.HI"}, {0x28, "DMUL"}, {0x29, "DADD"}, {0x2A, "DSETP"}, {0x2B, "DFMA"},
        {0x30, "HADD2"}, {0x31, "HFMA2"}, {0x32, "HMUL2"}, {0x33, "HSET2"}, {0x34, "HSETP2"}, {0x3E, "F2FP"}, {0x40, "HMNMX2"}, {0x45, "I2FP"},
        {0x100, "FLO"}, {0x101, "BREV"}, {0x102, "FCHK"}, {0x104, "F2F"}, {0x105, "F2I"}, {0x106, "I2F"}, {0x107, "FRND"}, {0x108, "MUFU"}, {0x109, "POPC"}, {0x110, "F2F"}, {0x111, "F2I"}, {0x112, "I2F"}, {0x113, "FRND"},
        {0x119, "S2R"}, {0x120, "AL2P"}, {0x121, "ALD"}, {0x122, "AST"}, {0x123, "ISBERD"}, {0x127, "ISBEWR"}, {0x124, "OUT"}, {0x125, "PIXLD"}, {0x126, "IPA"},
        {0x160, "TEX"}, {0x161, "TEX"}, {0x163, "TLD4"}, {0x164, "TLD4"}, {0x166, "TLD"}, {0x167, "TLD"}, {0x169, "TMML"}, {0x16A, "TMML"}, {0x16C, "TXD"}, {0x16D, "TXD"}, {0x16F, "TXQ"}, {0x170, "TXQ"},
        {0x181, "LDG"}, {0x182, "LDC"}, {0x183, "LDL"}, {0x184, "LDS"}, {0x186, "STG"}, {0x187, "STL"}, {0x188, "STS"}, {0x189, "SHFL"}, {0x18C, "ATOMS"}, {0x18D, "ATOMS.CAS"}, {0x18E, "RED"}, {0x18F, "CCTL"}, {0x192, "MEMBAR"},
        {0x1A1, "MATCH"}, {0x1A3, "ATOMG"}, {0x1A6, "RED"}, {0x1A8, "ATOMG"}, {0x1A9, "ATOMG.CAS"}, {0x1C2, "R2UR"}, {0x1C3, "S2UR"}, {0x1C4, "REDUX"}};
    static const std::map<u32, const char*> uniform = {{0x82, "UMOV"}, {0x83, "UP2UR"}, {0x85, "UIMNMX"}, {0x86, "VOTEU"}, {0x87, "USEL"}, {0x8C, "UISETP"}, {0x90, "UIADD3"}, {0x91, "ULEA"}, {0x92, "ULOP3"}, {0x96, "UPRMT"},
        {0x99, "USHF"}, {0x9A, "USGXT"}, {0x9B, "UBMSK"}, {0x9C, "UPLOP3"}, {0xA4, "UIMAD"}, {0xA5, "UIMAD.WIDE"}, {0xA7, "UIMAD.HI"}, {0xB8, "ULDC"}, {0xB9, "ULDC"}, {0xBB, "ULDC"}, {0xBA, "UF2FP"}, {0xBD, "UFLO"}, {0xBE, "UBREV"}, {0xBF, "UPOPC"}};
    const u32 l = op & 0x1FF;
    if (const auto it = uniform.find(l); it != uniform.end()) return it->second;
    if (const auto it = low.find(l); it != low.end()) return it->second;
    switch (op) { case 0x998: case 0x99A: case 0xB97: case 0xB99: case 0xF97: return "SULD"; case 0x99C: case 0x99E: case 0xB9B: case 0xB9D: case 0xF9B: return "SUST"; case 0x394: case 0x396: case 0x593: return "SUATOM"; case 0x3A0: case 0x59F: return "SURED"; case 0xB1D: return "BAR"; default: return nullptr; }
}

class Ampere final : public Translator {
public:
    using Translator::Translator;

    void Run(const Cfg& cfg, const CodeReader& read) {
        texture_pool = cfg.texture_pool;
        desktop_gobs_ = true;
        using End = shader::Block::End;
        for (const shader::Block& b : cfg.blocks) {
            p_.blocks.push_back({});
            block_ = &p_.blocks.back();
            block_->begin = b.begin;
            block_->end = b.end_kind;
            block_->target = b.target;
            block_->fallthrough = b.fallthrough;
            block_->cases = b.cases;
            block_->has_fallthrough = b.has_fallthrough;
            const bool ends = b.end_kind != End::Fallthrough;
            shfl_.clear();
            laneid_.clear();
            reg_value_.clear();
            for (size_t k = 0; k < b.insns.size(); ++k) {
                offset_ = b.insns[k];
                ReadAmpere(read, shader::CodeOffset(offset_), i_);
                if (i_.Bits(12, 4) == 15) continue; // never executes
                Set();
                guard_.reset();
                if (ends && k + 1 == b.insns.size()) break;
                if (i_.Bits(12, 3) != 7 || i_.Bit(15)) guard_ = u_ ? UPred(i_.Bits(12, 3), i_.Bit(15)) : Pred(i_.Bits(12, 3), i_.Bit(15));
                One();
            }
            guard_.reset();
            if ((b.end_kind == End::Kill || b.end_kind == End::CondKill) && hdr_ && hdr_->shader_type != ShaderType::Pixel) Unsupported("KILL outside a pixel shader");
            switch (b.end_kind) {
            case End::Switch: {
                const bool u = i_.Op() == 0x958;
                u32 v = u ? UReg(i_.Bits(24, 6)) : Reg(i_.Bits(24, 8));
                if (b.has_fallthrough) v = Emit(Opcode::Select, Type::U32, {Both(Pred(i_.Bits(12, 3), i_.Bit(15)), Pred(i_.Bits(87, 3), i_.Bit(90))), v, ImmU(0x80000001u)});
                block_->cond = v;
                break;
            }
            case End::CondJump: case End::CondExit: case End::CondKill: {
                u32 c = Pred(i_.Bits(12, 3), i_.Bit(15));
                if (i_.Op() == 0x547) c = Both(c, UPred(i_.Bits(24, 3), i_.Bit(27)));
                if (i_.Op() != 0x944 && i_.Op() != 0x950) c = Both(c, Pred(i_.Bits(87, 3), i_.Bit(90)));
                block_->cond = c;
                break;
            }
            default: break;
            }
        }
        name_ = nullptr;
        Finish();
    }

private:
    AmpereInsn i_;
    bool u_ = false;          // computes with uniform registers
    std::string named_;

    void Set() {
        const char* n = AmpereName(i_.Op());
        named_ = n ? n : "instruction " + Hex(i_.Op());
        name_ = named_.c_str();
        u_ = AmpereUniform(i_.Op());
        insn_ = Insn{};
        insn_.raw = i_.lo; // (what a refusal shows)
        src_b_.reset(); src_b_hi_.reset(); address_.reset(); image_handle_.reset();
        fmz_ = false;
    }
    // A Maxwell instruction of the same meaning, for the parts the two share.
    void Maxwell(u32 rd, u32 ra, u64 raw) {
        insn_ = Insn{};
        insn_.rd = static_cast<u8>(rd);
        insn_.ra = static_cast<u8>(ra);
        insn_.raw = raw | rd | u64{ra} << 8;
    }

    // ---- registers and predicates ---------------------------------------------------------------
    u32 UReg(u32 r) { return r == 63 ? ImmU(0) : Reg(kUniformReg + r); }
    u32 UPred(u32 q, bool neg = false) { return Pred(q == 7 ? 7 : kUniformPred + q, neg); }
    u32 Both(u32 a, u32 b) {
        const auto is = [&](u32 v) { return p_.insts[v].op == Opcode::Imm && p_.insts[v].imm == 1; };
        return is(a) ? b : is(b) ? a : Emit(Opcode::LAnd, Type::U1, {a, b});
    }
    u32 Or1(u32 a, u32 b) { return Emit(Opcode::LOr, Type::U1, {a, b}); }
    u32 Not1(u32 a) { return Emit(Opcode::LNot, Type::U1, {a}); }
    // A predicate operand (with its "not" bit after it) or result, of the instruction's kind.
    u32 P(unsigned at) { return u_ ? UPred(i_.Bits(at, 3), i_.Bit(at + 3)) : Pred(i_.Bits(at, 3), i_.Bit(at + 3)); }
    void SetP(unsigned at, u32 v) { const u32 q = i_.Bits(at, 3); if (q != 7) SetPred(u_ ? kUniformPred + q : q, v); }
    u32 Rd() const { return u_ ? (i_.Bits(16, 6) == 63 ? 255 : kUniformReg + i_.Bits(16, 6)) : i_.Bits(16, 8); }
    void SetD(u32 v, u32 k = 0) { // the result, or word k of it
        const u32 r = Rd();
        if (r == 255 || (!u_ && r + k >= 255) || (u_ && r + k >= kUniformReg + 63)) return;
        SetReg(r + k, v);
    }
    u32 R(unsigned at, u32 k = 0) { // a register field's word k
        if (u_) { const u32 r = i_.Bits(at, 6); return r + k >= 63 ? ImmU(0) : UReg(r + k); }
        return RegAt(i_.Bits(at, 8), k);
    }
    u32 UAt(unsigned at, u32 k = 0) { const u32 r = i_.Bits(at, 6); return r + k >= 63 ? ImmU(0) : UReg(r + k); }

    // ---- constant buffers -------------------------------------------------------------------------
    // Buffers 24..31 are the root tables: one after another in one slot.
    bool Slot(u32& slot, u32& offset) {
        if (slot >= 24) { offset += (slot - 24) * 256; slot = kRootTableSlot; return true; }
        return slot < kRootTableSlot || Unsupported("constant buffer " + std::to_string(slot));
    }
    // The address a constant buffer descriptor in a pair of uniform registers gives: bits 44:0 the address / 16.
    std::pair<u32, u32> DescriptorAddress(u32 ur) {
        const u32 lo = UReg(ur), hi = UReg(ur == 63 ? 63 : ur + 1);
        p_.uses_global = true;
        return {U(Opcode::Shl, {lo, ImmU(4)}), U(Opcode::Or, {U(Opcode::Shl, {U(Opcode::And, {hi, ImmU(0x1FFF)}), ImmU(4)}), U(Opcode::ShrU, {lo, ImmU(28)})})};
    }
    std::pair<u32, u32> Plus(std::pair<u32, u32> a, u32 off) { // a 64-bit address and a 32-bit unsigned distance
        const u32 lo = U(Opcode::IAdd, {a.first, off});
        return {lo, U(Opcode::IAdd, {a.second, Sel(Cmp(I_Lt, lo, a.first), ImmU(1), ImmU(0))})};
    }
    u32 CbufOperand(u32 k = 0) { // the operand in bits 63:32, word k
        u32 slot = i_.Bits(54, 5), offset = i_.Bits(38, 16) + 4 * k;
        if (i_.Bit(91)) {
            const auto a = Plus(DescriptorAddress(i_.Bits(32, 6)), ImmU(offset));
            return Emit(Opcode::GlobalLoad, Type::U32, {a.first, a.second});
        }
        if (!Slot(slot, offset)) return ImmU(0);
        return Cbuf(slot, offset);
    }

    // ---- operands ---------------------------------------------------------------------------------
    u32 Form() const { return i_.Bits(9, 3); }
    bool Swapped() const { return Form() == 2 || Form() == 3 || Form() == 7; } // the operand in 63:32 is the third source
    u32 Wide32(u32 k = 0) { // the operand in bits 63:32
        switch (Form()) {
        case 1: return R(32, k);
        case 2: case 4: return ImmU(k ? 0 : i_.Bits(32, 32));
        case 3: case 5: return CbufOperand(k);
        default: return UAt(32, k); // 6, 7
        }
    }
    bool Immediate() const { return Form() == 2 || Form() == 4; }
    // A source and its modifiers: abs and neg, or for integers neg alone (IADD3 and LEA: the complement with .X).
    struct Src { u32 v = 0; bool abs = false, neg = false; };
    Src A(u32 k = 0) { return {R(24, k), i_.Bit(73), i_.Bit(72)}; }
    Src Field(bool wide, u32 k) { return wide ? Src{Wide32(k), !Immediate() && i_.Bit(62), !Immediate() && i_.Bit(63)} : Src{R(64, k), i_.Bit(74), i_.Bit(75)}; }
    Src B(u32 k = 0) { return Field(!Swapped(), k); }
    Src C(u32 k = 0) { return Field(Swapped(), k); }
    // The second of two sources, which stands in either place.
    Src B2() { return Field(true, 0); }
    u32 Fl(const Src& s) { return FMod(s.v, s.abs, s.neg); }
    void Mode(bool multiply) { // .FTZ, the rounding mode, .DNZ
        if (i_.Bits(78, 2)) p_.notes.push_back(std::string(Name()) + " at " + Hex(offset_) + ": a directed rounding done as round to nearest");
        if (i_.Bit(80)) p_.notes.push_back(std::string(Name()) + " at " + Hex(offset_) + ": flush-to-zero not applied (denormals kept)");
        fmz_ = multiply && i_.Bit(76);
    }
    bool Combine(unsigned at, u32 r, unsigned acc, u32& p, u32& q) { // r and its negation, combined with a predicate
        const u32 bop = i_.Bits(at, 2);
        if (bop == 3) return Unsupported("combining operation 3");
        const u32 c = P(acc);
        p = Logic(bop, r, c);
        q = i_.Bits(84, 3) == 7 ? p : Logic(bop, Not1(r), c);
        return true;
    }

    // ---- 32-bit floats -----------------------------------------------------------------------------
    bool Fadd() { Mode(false); SetD(Sat(Emit(Opcode::FAdd, Type::F32, {Fl(A()), Fl(B2())}), i_.Bit(77))); return true; }
    bool Ffma() {
        Mode(true);
        const u32 a = Fl(A()), b = Fl(B()), c = Fl(C());
        SetD(Sat(Fma(a, b, c), i_.Bit(77)));
        return true;
    }
    bool Fmul() {
        Mode(true);
        static constexpr float kScale[8] = {1.0f, 0.125f, 0.25f, 0.5f, 1.0f, 2.0f, 4.0f, 8.0f}; // (4 is none)
        const u32 scale = i_.Bits(84, 3);
        u32 a = Fl(A());
        if (scale != 4 && scale) a = Emit(Opcode::FMul, Type::F32, {a, ImmF(std::bit_cast<u32>(kScale[scale]))});
        const u32 b = Fl(B());
        SetD(Sat(Mul(a, b), i_.Bit(77)));
        return true;
    }
    bool Fmnmx() {
        if (i_.Bit(82)) return Unsupported("FMNMX .XORSIGN");
        const u32 a = Fl(A()), b = Fl(B()), min = P(87);
        u32 v = Emit(Opcode::Select, Type::F32, {min, Emit(Opcode::FMin, Type::F32, {a, b}), Emit(Opcode::FMax, Type::F32, {a, b})});
        if (i_.Bit(81)) v = Emit(Opcode::Select, Type::F32, {Emit(Opcode::FCmp, Type::U1, {a, b}, F_Nan), ImmF(0x7FFFFFFF), v}); // .NAN
        SetD(v);
        return true;
    }
    bool Fset() {
        const u32 r = Emit(Opcode::FCmp, Type::U1, {Fl(A()), Fl(B())}, i_.Bits(76, 4));
        u32 p, q;
        if (!Combine(74, r, 87, p, q)) return false;
        SetD(Sel(p, ImmU(0x3F800000u), ImmU(0)));
        return true;
    }
    bool Fsetp() {
        const u32 r = Emit(Opcode::FCmp, Type::U1, {Fl(A()), Fl(B())}, i_.Bits(76, 4));
        u32 p, q;
        if (!Combine(74, r, 87, p, q)) return false;
        SetP(81, p); SetP(84, q);
        return true;
    }
    bool Mufu() {
        const u32 fn = i_.Bits(74, 6);
        const bool half = i_.Bit(73);
        const Src s = B();
        u32 x = half ? FMod(Emit(Opcode::HalfToF32, Type::F32, {U(s.v)}, i_.Bits(60, 2) & 1), s.abs, s.neg) : Fl(s);
        Opcode op;
        switch (fn) {
        case 0: case 1: x = Emit(Opcode::FMul, Type::F32, {x, ImmF(0x40C90FDBu)}); op = fn ? Opcode::FSin : Opcode::FCos; break; // (the angle is in turns)
        case 2: op = Opcode::FExp2; break;
        case 3: op = Opcode::FLog2; break;
        case 4: op = Opcode::FRcp; break;
        case 5: op = Opcode::FRsq; break;
        case 8: op = Opcode::FSqrt; break;
        case 9: { // TANH: (e - 1) / (e + 1) with e = 2^(2x / ln 2); far from zero it is 1
            const u32 t = Emit(Opcode::FMin, Type::F32, {Emit(Opcode::FMax, Type::F32, {x, ImmF(0xC1200000u)}), ImmF(0x41200000u)});
            const u32 e = Emit(Opcode::FExp2, Type::F32, {Emit(Opcode::FMul, Type::F32, {t, ImmF(0x4038AA3Bu)})});
            const u32 one = ImmF(0x3F800000u);
            const u32 v = Emit(Opcode::FMul, Type::F32, {Emit(Opcode::FAdd, Type::F32, {e, ImmF(0xBF800000u)}), Emit(Opcode::FRcp, Type::F32, {Emit(Opcode::FAdd, Type::F32, {e, one})})});
            SetD(half ? Emit(Opcode::F32ToHalf, Type::U32, {v}) : v);
            return true;
        }
        default: return Unsupported("function " + std::to_string(fn));
        }
        const u32 v = Emit(op, Type::F32, {x});
        SetD(half ? Emit(Opcode::F32ToHalf, Type::U32, {v}) : v);
        return true;
    }
    bool Fswzadd() { // for the thread at place k of its quad, bits 7 - 2k and 6 - 2k: a + b, a - b, b - a, b
        Mode(false);
        const u32 ops = i_.Bits(32, 8), ra = i_.Bits(24, 8), rb = i_.Bits(64, 8);
        const auto it = shfl_.find(ra);
        const u32 lane = it == shfl_.end() || it->second.first != rb ? 0 : it->second.second;
        if ((lane == 1 && ops == 0x66) || (lane == 2 && ops == 0x5A)) {
            SetD(Emit(Opcode::FDeriv, Type::F32, {F(Reg(rb))}, lane - 1));
            return true;
        }
        p_.specials.insert(0);
        const u32 at = U(Opcode::Shl, {U(Opcode::Xor, {U(Opcode::And, {Emit(Opcode::GetSpecial, Type::U32, {}, 0u), ImmU(3)}), ImmU(3)}), ImmU(1)});
        const u32 what = U(Opcode::And, {U(Opcode::ShrU, {ImmU(ops), at}), ImmU(3)});
        const u32 a = F(Reg(ra)), b = F(Reg(rb));
        const auto pick = [&](u32 is, u32 yes, u32 no) { return Emit(Opcode::Select, Type::F32, {Cmp(I_Eq, what, ImmU(is)), yes, no}); };
        const u32 x = pick(3, ImmF(0), pick(2, Emit(Opcode::FNeg, Type::F32, {a}), a)), y = pick(1, Emit(Opcode::FNeg, Type::F32, {b}), b);
        SetD(Emit(Opcode::FAdd, Type::F32, {x, y}));
        return true;
    }

    // ---- doubles -----------------------------------------------------------------------------------
    Pair Double(bool wide) { // a pair of registers; an immediate is a double's high word
        Pair v = !wide ? Pair{R(64, 0), R(64, 1)} : Immediate() ? Pair{ImmU(0), ImmU(i_.Bits(32, 32))} : Pair{U(Wide32(0)), U(Wide32(1))};
        return DMod(v, wide ? !Immediate() && i_.Bit(62) : i_.Bit(74), wide ? !Immediate() && i_.Bit(63) : i_.Bit(75));
    }
    Pair DoubleA() { return DMod({R(24, 0), R(24, 1)}, i_.Bit(73), i_.Bit(72)); }
    void SetPairD(Pair v) { SetD(v.lo); SetD(v.hi, 1); }
    bool Dadd() { Mode(false); const Pair a = DoubleA(), b = Double(Swapped()); SetPairD(Wide2(W_FAdd, {a.lo, a.hi, b.lo, b.hi})); return true; }
    bool Dmul() { Mode(false); const Pair a = DoubleA(), b = Double(true); SetPairD(Wide2(W_FMul, {a.lo, a.hi, b.lo, b.hi})); return true; }
    bool Dfma() {
        Mode(false);
        const Pair a = DoubleA(), b = Double(!Swapped()), c = Double(Swapped());
        SetPairD(Wide2(W_FFma, {a.lo, a.hi, b.lo, b.hi, c.lo, c.hi}));
        return true;
    }
    bool Dsetp() {
        const Pair a = DoubleA(), b = Double(true);
        u32 p, q;
        if (!Combine(74, Emit(Opcode::WideCmp, Type::U1, {a.lo, a.hi, b.lo, b.hi}, i_.Bits(76, 4)), 87, p, q)) return false;
        SetP(81, p); SetP(84, q);
        return true;
    }

    // ---- pairs of halves ----------------------------------------------------------------------------
    bool HalfA(u32 out[2]) { const Src s = A(); return HalfOperand(U(s.v), i_.Bits(74, 2), s.neg, s.abs, out); }
    bool HalfField(bool wide, u32 out[2]) {
        if (wide) return HalfOperand(U(Wide32()), Immediate() ? 0 : i_.Bits(60, 2), !Immediate() && i_.Bit(63), !Immediate() && i_.Bit(62), out);
        return HalfOperand(R(64), i_.Bits(81, 2), i_.Bit(84), i_.Bit(83), out);
    }
    bool HalfModes(bool to_predicates = false) {
        if (!to_predicates && i_.Bit(85)) return Unsupported("half precision with bit 85");
        if (i_.Bit(80)) p_.notes.push_back(std::string(Name()) + " at " + Hex(offset_) + ": flush-to-zero not applied (half denormals kept)");
        return true;
    }
    bool HalfDone(const u32 r[2]) {
        insn_.rd = static_cast<u8>(i_.Bits(16, 8));
        HalfResult(r, i_.Bits(78, 2), i_.Bit(77));
        return true;
    }
    bool Hadd2() {
        u32 a[2], b[2];
        if (!HalfModes() || !HalfA(a) || !HalfField(true, b)) return false;
        const u32 r[2] = {Emit(Opcode::FAdd, Type::F32, {a[0], b[0]}), Emit(Opcode::FAdd, Type::F32, {a[1], b[1]})};
        return HalfDone(r);
    }
    bool Hmul2() {
        u32 a[2], b[2];
        fmz_ = i_.Bit(76);
        if (!HalfModes() || !HalfA(a) || !HalfField(true, b)) return false;
        const u32 r[2] = {Mul(a[0], b[0]), Mul(a[1], b[1])};
        return HalfDone(r);
    }
    bool Hfma2() {
        u32 a[2], b[2], c[2];
        fmz_ = i_.Bit(76);
        const bool relu = i_.Bit(79);
        if (!HalfModes() || !HalfA(a) || !HalfField(!Swapped(), b) || !HalfField(Swapped(), c)) return false;
        if (i_.Bit(86)) { std::swap(b[0], b[1]); b[0] = Emit(Opcode::FNeg, Type::F32, {b[0]}); } // .H0_NH1, for products of complex numbers
        u32 r[2] = {Fma(a[0], b[0], c[0]), Fma(a[1], b[1], c[1])};
        if (relu) { // negative results are 0 where the predicate holds
            const u32 on = P(87);
            for (u32& v : r) v = Emit(Opcode::Select, Type::F32, {on, Emit(Opcode::FMax, Type::F32, {v, ImmF(0)}), v});
            insn_.rd = static_cast<u8>(i_.Bits(16, 8));
            HalfResult(r, i_.Bit(78), i_.Bit(77));
            return true;
        }
        return HalfDone(r);
    }
    bool Hmnmx2() {
        if (i_.Bit(82)) return Unsupported("HMNMX2 .XORSIGN");
        u32 a[2], b[2], r[2];
        if (!HalfModes() || !HalfA(a) || !HalfField(true, b)) return false;
        const u32 min = P(87);
        for (u32 k = 0; k < 2; ++k) {
            r[k] = Emit(Opcode::Select, Type::F32, {min, Emit(Opcode::FMin, Type::F32, {a[k], b[k]}), Emit(Opcode::FMax, Type::F32, {a[k], b[k]})});
            if (i_.Bit(81)) r[k] = Emit(Opcode::Select, Type::F32, {Emit(Opcode::FCmp, Type::U1, {a[k], b[k]}, F_Nan), ImmF(0x7FFFFFFF), r[k]});
        }
        insn_.rd = static_cast<u8>(i_.Bits(16, 8));
        HalfResult(r, i_.Bit(78), false);
        return true;
    }
    bool Hset2(bool to_predicates) {
        u32 a[2], b[2], r[2];
        if (!HalfModes(to_predicates) || !HalfA(a) || !HalfField(true, b)) return false; // (its bit is part of the second predicate's number)
        const u32 bop = i_.Bits(69, 2), acc = P(87);
        if (bop == 3) return Unsupported("combining operation 3");
        for (u32 k = 0; k < 2; ++k) r[k] = Emit(Opcode::FCmp, Type::U1, {a[k], b[k]}, i_.Bits(76, 4));
        if (to_predicates) {
            if (i_.Bit(71)) { r[0] = Emit(Opcode::LAnd, Type::U1, {r[0], r[1]}); r[1] = Not1(r[0]); }
            const u32 p = Logic(bop, r[0], acc), q = Logic(bop, r[1], acc);
            SetP(81, p); SetP(84, q);
            return true;
        }
        const u32 yes = i_.Bit(71) ? 0x3C00u : 0xFFFFu;
        SetD(U(Opcode::Or, {Sel(Logic(bop, r[0], acc), ImmU(yes), ImmU(0)), Sel(Logic(bop, r[1], acc), ImmU(yes << 16), ImmU(0))}));
        return true;
    }

    // ---- integers -----------------------------------------------------------------------------------
    struct Sum3 { u32 value, over1, over2; }; // the sum, whether it is 2^32 or more, 2^33 or more
    // a + b + c + carries, counted: each addition that wraps is one more 2^32.
    Sum3 Add3(const std::vector<u32>& terms, const std::vector<u32>& carries, bool count) {
        u32 v = terms[0], wraps = ImmU(0);
        const auto add = [&](u32 x) {
            if (p_.insts[x].op == Opcode::Imm && !p_.insts[x].imm) return;
            const u32 s = U(Opcode::IAdd, {v, x});
            if (count) wraps = U(Opcode::IAdd, {wraps, Sel(Cmp(I_Lt, s, x), ImmU(1), ImmU(0))});
            v = s;
        };
        for (size_t k = 1; k < terms.size(); ++k) add(terms[k]);
        for (u32 c : carries) add(Sel(c, ImmU(1), ImmU(0)));
        if (!count) return {v, 0, 0};
        return {v, Cmp(I_Ne, wraps, ImmU(0)), Cmp(I_Gt, wraps, ImmU(1))};
    }
    bool Iadd3() {
        const Src s[3] = {A(), B(), C()};
        const bool x = i_.Bit(74), count = i_.Bits(81, 3) != 7 || i_.Bits(84, 3) != 7;
        std::vector<u32> terms, carries;
        for (u32 k = 0; k < 3; ++k) {
            // (bit 74 is .X here, not the third source's abs)
            if (!s[k].neg) { terms.push_back(U(s[k].v)); continue; }
            if (x || count) { // a complement, plus one without .X
                terms.push_back(U(Opcode::Not, {U(s[k].v)}));
                if (!x) carries.push_back(ImmB(true));
            } else terms.push_back(U(Opcode::INeg, {U(s[k].v)}));
        }
        if (x) for (unsigned at : {87u, 77u}) if (i_.Bits(at, 4) != 15) carries.push_back(P(at));
        const Sum3 r = Add3(terms, carries, count);
        if (count) { SetP(81, r.over1); SetP(84, r.over2); }
        SetD(r.value);
        return true;
    }
    bool Lea() {
        const u32 n = i_.Bits(75, 5), a = R(24);
        const bool high = i_.Bit(80), x = i_.Bit(74), neg = i_.Bit(72), count = i_.Bits(81, 3) != 7;
        const bool nb = !Immediate() && !Swapped() && i_.Bit(63);
        if (Swapped()) return Unsupported("LEA with this form");
        const u32 b = U(Wide32());
        u32 v = !high ? U(Opcode::Shl, {a, ImmU(n)}) : n ? U(Opcode::Or, {U(Opcode::Shl, {R(64), ImmU(n)}), U(Opcode::ShrU, {a, ImmU(32 - n)})}) : R(64);
        std::vector<u32> carries, terms;
        for (auto [t, negated] : {std::pair{v, neg}, std::pair{b, nb}}) {
            if (!negated) { terms.push_back(t); continue; }
            if (!x && !count) { terms.push_back(U(Opcode::INeg, {t})); continue; }
            terms.push_back(U(Opcode::Not, {t}));
            if (!x) carries.push_back(ImmB(true));
        }
        if (x) carries.push_back(P(87));
        const Sum3 r = Add3(terms, carries, count);
        if (count) SetP(81, r.over1);
        SetD(r.value);
        return true;
    }
    u32 Lut3(u32 lut, u32 a, u32 b, u32 c) {
        switch (lut) { // the usual ones, plainly
        case 0x00: return ImmU(0);
        case 0xFF: return ImmU(~0u);
        case 0xF0: return a;
        case 0xCC: return b;
        case 0xAA: return c;
        case 0x0F: return U(Opcode::Not, {a});
        case 0x33: return U(Opcode::Not, {b});
        case 0x55: return U(Opcode::Not, {c});
        case 0xC0: return U(Opcode::And, {a, b});
        case 0xFC: return U(Opcode::Or, {a, b});
        case 0x3C: return U(Opcode::Xor, {a, b});
        case 0x30: return U(Opcode::And, {a, U(Opcode::Not, {b})});
        case 0x80: return U(Opcode::And, {U(Opcode::And, {a, b}), c});
        case 0xFE: return U(Opcode::Or, {U(Opcode::Or, {a, b}), c});
        case 0x96: return U(Opcode::Xor, {U(Opcode::Xor, {a, b}), c});
        case 0xF8: return U(Opcode::Or, {a, U(Opcode::And, {b, c})});
        case 0xEA: return U(Opcode::Or, {U(Opcode::And, {a, b}), c});
        default: break;
        }
        const u32 na = U(Opcode::Not, {a}), nb = U(Opcode::Not, {b}), nc = U(Opcode::Not, {c});
        u32 r = ImmU(0);
        for (u32 k = 0; k < 8; ++k)
            if (lut >> k & 1) r = U(Opcode::Or, {r, U(Opcode::And, {U(Opcode::And, {k & 4 ? a : na, k & 2 ? b : nb}), k & 1 ? c : nc})});
        return r;
    }
    bool Lop3() {
        const u32 r = Lut3(i_.Bits(72, 8), U(R(24)), U(Field(!Swapped(), 0).v), U(Field(Swapped(), 0).v));
        if (i_.Bits(81, 3) != 7) { // whether the result is not zero, combined with a predicate (.PAND: and; else or)
            const u32 nz = Cmp(I_Ne, r, ImmU(0)), c = P(87);
            SetP(81, i_.Bit(80) ? Emit(Opcode::LAnd, Type::U1, {nz, c}) : i_.Bits(87, 4) == 15 ? nz : Or1(nz, c));
        }
        SetD(r);
        return true;
    }
    bool Plop3() {
        const u32 a = P(87), b = P(77), c = i_.Bit(67) && !u_ ? UPred(i_.Bits(68, 3), i_.Bit(71)) : P(68);
        const auto lut = [&](u32 t) {
            t &= 0xFF;
            if (t == 0xF0) return a;
            u32 r = ImmB(false);
            if (t == 0xFF) return ImmB(true);
            if (t == 0x80) return Both(Both(a, b), c);
            for (u32 k = 0; k < 8; ++k)
                if (t >> k & 1) r = Or1(r, Both(Both(k & 4 ? a : Not1(a), k & 2 ? b : Not1(b)), k & 1 ? c : Not1(c)));
            return r;
        };
        const u32 p = lut(i_.Bits(64, 3) | i_.Bits(72, 5) << 3), q = i_.Bits(84, 3) == 7 ? p : lut(i_.Bits(16, 8));
        SetP(81, p); SetP(84, q);
        return true;
    }
    bool Isetp() {
        const u32 a = R(24), b = U(Wide32()), sign = i_.Bit(73) ? static_cast<u32>(kIcmpSigned) : 0u, cond = i_.Bits(76, 3);
        u32 r = Cmp(cond | sign, a, b);
        if (i_.Bit(72) && cond != 0 && cond != 7) r = Emit(Opcode::Select, Type::U1, {Cmp(I_Eq, a, b), P(68), r}); // .EX: equal high words: as the low ones compared
        u32 p, q;
        if (!Combine(74, r, 87, p, q)) return false;
        SetP(81, p); SetP(84, q);
        return true;
    }
    bool Imad() {
        const Src a = A(), b = B(), c = C();
        const bool x = i_.Bit(74);
        u32 prod;
        const auto one = [&](u32 v, u32 is) { return p_.insts[v].op == Opcode::Imm && p_.insts[v].imm == is; };
        if (one(a.v, 0) || one(b.v, 0)) prod = ImmU(0); // IMAD.MOV
        else if (one(b.v, 1)) prod = U(a.v);           // IMAD.IADD
        else if (p_.insts[b.v].op == Opcode::Imm && std::has_single_bit(p_.insts[b.v].imm)) prod = U(Opcode::Shl, {U(a.v), ImmU(static_cast<u32>(std::countr_zero(p_.insts[b.v].imm)))}); // IMAD.SHL
        else prod = U(Opcode::IMul, {U(a.v), U(b.v)});
        if (a.neg != (b.neg)) prod = U(Opcode::INeg, {prod});
        const bool count = i_.Bits(81, 3) != 7;
        std::vector<u32> terms = {prod}, carries;
        if (!c.neg) terms.push_back(U(c.v));
        else if (!x && !count) terms.push_back(U(Opcode::INeg, {U(c.v)}));
        else { terms.push_back(U(Opcode::Not, {U(c.v)})); if (!x) carries.push_back(ImmB(true)); }
        if (one(terms[0], 0) && !x) std::swap(terms[0], terms[1]);
        if (x) carries.push_back(P(87));
        const Sum3 r = Add3(terms, carries, count);
        if (count) SetP(81, r.over1);
        SetD(r.value);
        return true;
    }
    bool ImadWide(bool high) { // a * b + a 64-bit c; the whole or the high word of it
        const u32 a = R(24), b = U(Field(!Swapped(), 0).v);
        const bool sign = i_.Bit(73);
        // (the third source has bit 75 as its sign; an immediate is widened with zeros)
        Pair c{U(Field(Swapped(), 0).v), U(Field(Swapped(), 1).v)};
        const u32 lo = U(Opcode::IMul, {a, b}), hi = U(Opcode::IMulHi, {a, b}, sign);
        if (i_.Bit(74)) return Unsupported(".X");
        if (!Immediate() || !Swapped()) if (Swapped() ? i_.Bit(63) : i_.Bit(75)) c = Negated(c);
        const u32 l = U(Opcode::IAdd, {lo, c.lo}), carry = Sel(Cmp(I_Lt, l, lo), ImmU(1), ImmU(0));
        const Sum3 h = Add3({hi, c.hi, carry}, {}, i_.Bits(81, 3) != 7);
        if (i_.Bits(81, 3) != 7) SetP(81, h.over1);
        if (high) SetD(h.value);
        else { SetD(l); SetD(h.value, 1); }
        return true;
    }
    bool Imnmx() {
        if (i_.Bit(74)) return Unsupported("IMNMX of 64 bits");
        const u32 a = R(24), b = U(Wide32()), min = P(87);
        const u32 lt = Cmp(I_Lt | (i_.Bit(73) ? kIcmpSigned : 0u), a, b);
        SetD(Sel(min, Sel(lt, a, b), Sel(lt, b, a)));
        return true;
    }
    bool Iabs() { const u32 v = U(Wide32()); SetD(Sel(Cmp(I_Lt | kIcmpSigned, v, ImmU(0)), U(Opcode::INeg, {v}), v)); return true; }
    bool Shf() {
        const u32 type = i_.Bits(73, 2), width = type < 2 ? 64 : 32;
        const bool sign = type == 0 || type == 2, right = i_.Bit(76), high = i_.Bit(80);
        const u32 lo = R(24), hi = U(Field(Swapped(), 0).v), amount = U(Field(!Swapped(), 0).v);
        const auto shr = [&](u32 v, u32 n) { return U(sign ? Opcode::ShrS : Opcode::ShrU, {v, n}); };
        if (const auto k = ConstValue(amount)) {
            const u32 n = i_.Bit(75) ? *k & (width - 1) : std::min(*k, width);
            const auto or_ = [&](u32 x, u32 y) { return U(Opcode::Or, {x, y}); };
            const auto zero = [&](u32 v) { const auto c = ConstValue(v); return c && !*c; };
            u32 r;
            if (right) {
                if (high) r = n >= 32 ? (sign ? shr(hi, ImmU(31)) : ImmU(0)) : n ? shr(hi, ImmU(n)) : hi;
                else if (n >= 32) r = n == 32 ? hi : n < 64 ? shr(hi, ImmU(n - 32)) : sign ? shr(hi, ImmU(31)) : ImmU(0);
                else r = !n ? lo : zero(hi) ? U(Opcode::ShrU, {lo, ImmU(n)}) : or_(U(Opcode::ShrU, {lo, ImmU(n)}), U(Opcode::Shl, {hi, ImmU(32 - n)}));
            } else {
                if (!high) r = n >= 32 ? ImmU(0) : n ? U(Opcode::Shl, {lo, ImmU(n)}) : lo;
                else if (n >= 32) r = n == 32 ? lo : n < 64 ? U(Opcode::Shl, {lo, ImmU(n - 32)}) : ImmU(0);
                else r = !n ? hi : zero(hi) ? U(Opcode::ShrU, {lo, ImmU(32 - n)}) : or_(U(Opcode::Shl, {hi, ImmU(n)}), U(Opcode::ShrU, {lo, ImmU(32 - n)}));
            }
            SetD(r);
            return true;
        }
        const u32 n = i_.Bit(75) ? U(Opcode::And, {amount, ImmU(width - 1)}) : Sel(Cmp(I_Gt, amount, ImmU(width)), ImmU(width), amount);
        // (the IR's shifts by 32 or more give 0, or the sign)
        const u32 back = U(Opcode::IAdd, {ImmU(32), U(Opcode::INeg, {n})}), past = U(Opcode::IAdd, {n, ImmU(~31u)}), big = Cmp(I_Ge, n, ImmU(32));
        u32 r;
        if (right) r = high ? shr(hi, n) : Sel(big, shr(hi, past), U(Opcode::Or, {U(Opcode::ShrU, {lo, n}), U(Opcode::Shl, {hi, back})}));
        else r = !high ? U(Opcode::Shl, {lo, n}) : Sel(big, U(Opcode::Shl, {lo, past}), U(Opcode::Or, {U(Opcode::Shl, {hi, n}), U(Opcode::ShrU, {lo, back})}));
        SetD(r);
        return true;
    }
    bool Sgxt() {
        const u32 a = R(24), bits = U(Wide32());
        const bool sign = i_.Bit(73);
        const auto extend = [&](u32 up) { return U(sign ? Opcode::ShrS : Opcode::ShrU, {U(Opcode::Shl, {a, up}), up}); };
        if (const auto k = ConstValue(bits)) {
            const u32 n = i_.Bit(75) ? *k & 31 : *k;
            SetD(n >= 32 ? a : n ? extend(ImmU(32 - n)) : ImmU(0));
            return true;
        }
        const u32 n = i_.Bit(75) ? U(Opcode::And, {bits, ImmU(31)}) : bits;
        const u32 v = extend(U(Opcode::IAdd, {ImmU(32), U(Opcode::INeg, {n})}));
        SetD(Sel(Cmp(I_Ge, n, ImmU(32)), a, Sel(Cmp(I_Eq, n, ImmU(0)), ImmU(0), v)));
        return true;
    }
    bool Bmsk() { // `width` ones from bit `pos` up
        u32 pos = R(24), width = U(Wide32());
        if (i_.Bit(75)) { pos = U(Opcode::And, {pos, ImmU(31)}); width = U(Opcode::And, {width, ImmU(31)}); }
        SetD(U(Opcode::Shl, {LowMask(width), pos}));
        return true;
    }
    bool Prmt() {
        const u32 mode = i_.Bits(72, 3);
        if (mode > 6) return Unsupported("PRMT mode " + std::to_string(mode));
        SetD(Permute(R(24), U(Field(!Swapped(), 0).v), U(Field(Swapped(), 0).v), mode));
        return true;
    }
    bool Flo() {
        u32 b = U(Wide32());
        if (!Immediate() && i_.Bit(63)) b = U(Opcode::Not, {b});
        u32 r = U(Opcode::FindMsb, {b}, i_.Bit(73));
        const u32 found = Cmp(I_Ne, r, ImmU(~0u));
        if (i_.Bit(74)) r = Sel(found, U(Opcode::IAdd, {ImmU(31), U(Opcode::INeg, {r})}), r);
        SetP(81, found);
        SetD(r);
        return true;
    }
    bool Popc() { u32 b = U(Wide32()); if (!Immediate() && i_.Bit(63)) b = U(Opcode::Not, {b}); SetD(U(Opcode::Popc, {b})); return true; }
    bool Brev() {
        u32 v = U(Wide32());
        for (auto [mask, n] : {std::pair{0x55555555u, 1u}, std::pair{0x33333333u, 2u}, std::pair{0x0F0F0F0Fu, 4u}, std::pair{0x00FF00FFu, 8u}, std::pair{0x0000FFFFu, 16u}})
            v = U(Opcode::Or, {U(Opcode::And, {U(Opcode::ShrU, {v, ImmU(n)}), ImmU(mask)}), U(Opcode::Shl, {U(Opcode::And, {v, ImmU(mask)}), ImmU(n)})});
        SetD(v);
        return true;
    }
    bool Select(bool floats) { const u32 c = P(87), a = floats ? U(FMod(R(24), i_.Bit(73), i_.Bit(72))) : R(24), b = floats ? U(Fl(B())) : U(Wide32()); // (FSEL: the second can be turned negative)
         SetD(Emit(Opcode::Select, Type::U32, {c, a, b})); return true; }
    bool Mov() {
        if (!u_ && i_.Bits(72, 4) != 0xF && i_.Bits(72, 4) != 1) return Unsupported("lane mask " + Hex(i_.Bits(72, 4)));
        SetD(U(Wide32()));
        return true;
    }

    // ---- conversions (the forms of the Maxwell instructions) ------------------------------------------
    void ConversionSource(bool wide) { src_b_ = U(Wide32()); if (wide) src_b_hi_ = Immediate() ? ImmU(0) : U(Wide32(1)); if (wide && Immediate()) std::swap(src_b_, src_b_hi_); }
    u64 SourceBits() const { return Immediate() ? 0 : u64{i_.Bit(63)} << 45 | u64{i_.Bit(62)} << 49; }
    bool ConvertF2f() {
        const u32 dst = i_.Bits(75, 2), src = i_.Bits(84, 2);
        ConversionSource(src == 3);
        Maxwell(i_.Bits(16, 8), 0, u64{dst} << 8 | u64{src} << 10 | SourceBits() | (src == 1 ? u64{i_.Bits(60, 2) & 1} << 41 : 0) | u64{i_.Bits(78, 2)} << 39 | u64{i_.Bit(80)} << 44);
        return F2f();
    }
    bool Frnd() { // to an integral value: F2F's .ROUND and the like
        const u32 size = i_.Bits(75, 2);
        if (i_.Bits(84, 2) != size) return Unsupported("FRND to another size");
        ConversionSource(size == 3);
        Maxwell(i_.Bits(16, 8), 0, u64{size} << 8 | u64{size} << 10 | SourceBits() | (size == 1 ? u64{i_.Bits(60, 2) & 1} << 41 : 0) | u64{1} << 42 | u64{i_.Bits(78, 2)} << 39 | u64{i_.Bit(80)} << 44);
        return F2f();
    }
    bool ConvertF2i() {
        const u32 dst = i_.Bits(75, 2), src = i_.Bits(84, 2);
        ConversionSource(src == 3);
        Maxwell(i_.Bits(16, 8), 0, u64{dst} << 8 | u64{src} << 10 | u64{i_.Bit(72)} << 12 | SourceBits() | (src == 1 ? u64{i_.Bits(60, 2) & 1} << 41 : 0) | u64{i_.Bits(78, 2)} << 39 | u64{i_.Bit(80)} << 44);
        return F2i();
    }
    bool ConvertI2f() {
        const u32 dst = i_.Bits(75, 2), src = i_.Bits(84, 2);
        ConversionSource(src == 3);
        Maxwell(i_.Bits(16, 8), 0, u64{dst} << 8 | u64{src} << 10 | u64{i_.Bit(74)} << 13 | (Immediate() || src > 1 ? 0 : u64{src == 1 ? (i_.Bits(60, 2) & 1) * 2 : i_.Bits(60, 2)} << 41) | (Immediate() ? 0 : SourceBits()));
        if (i_.Bits(78, 2)) p_.notes.push_back(std::string(Name()) + " at " + Hex(offset_) + ": a directed rounding done as round to nearest");
        return I2f();
    }
    bool I2fp() {
        const Src s = B2();
        u32 v = U(s.v);
        if (s.abs) v = Sel(Cmp(I_Lt | kIcmpSigned, v, ImmU(0)), U(Opcode::INeg, {v}), v);
        if (s.neg) v = U(Opcode::INeg, {v});
        SetD(Emit(i_.Bit(74) ? Opcode::CvtSToF : Opcode::CvtUToF, Type::F32, {v}));
        return true;
    }
    bool F2fp() { // two floats to two halves: the first operand in the high half; .MERGE: the third's low half there
        const bool merge = i_.Bit(78);
        const u32 low = Emit(Opcode::F32ToHalf, Type::U32, {Fl(B2())});
        const Src a = A();
        const u32 high = merge ? R(64) : Emit(Opcode::F32ToHalf, Type::U32, {Fl(a)});
        SetD(U(Opcode::Or, {low, U(Opcode::Shl, {high, ImmU(16)})}));
        return true;
    }
    // F2IP.U8: the second operand's integer in the low byte, the first's above it, saturated (which operand goes where, and that the
    // rounding is in bits 79:78: facts from the Lichii engine; .NTZ, bit 74, only says that a value that is no number raises nothing, a fact
    // from a comment in its tests).
    bool F2ip() {
        if (i_.Bits(64, 8) != 255 || (i_.Bits(72, 6) & ~4u)) return Unsupported("two floats to bytes with a mode or a third operand (mode " + Hex(i_.Bits(72, 6)) + ", third R" + std::to_string(i_.Bits(64, 8)) + ", rounding " + std::to_string(i_.Bits(78, 2)) + ")");
        const auto byte = [&](const Src& s) {
            const u32 r = Emit(Opcode::FRound, Type::F32, {Fl(s)}, i_.Bits(78, 2));
            const u32 n = Emit(Opcode::CvtFToU, Type::U32, {r});
            return Sel(Cmp(I_Lt, n, ImmU(255)), n, ImmU(255));
        };
        const u32 low = byte(B2()), high = byte(A());
        SetD(U(Opcode::Or, {low, U(Opcode::Shl, {high, ImmU(8)})}));
        return true;
    }
    bool FchkDivide() {
        if (i_.Bits(76, 6) & 0xF) return Unsupported("a check other than DIVIDE");
        SetP(81, SlowDivide(U(Fl(A())), U(Fl(B()))));
        return true;
    }

    // ---- predicates as bits, special registers -----------------------------------------------------------
    bool P2r() {
        const u32 at = 8 * i_.Bits(76, 2), mask = i_.Bits(32, 7);
        u32 bits = ImmU(0);
        for (u32 k = 0; k < 7; ++k) if (mask >> k & 1) bits = U(Opcode::Or, {bits, Sel(u_ ? UPred(k) : Pred(k), ImmU(1u << (k + at)), ImmU(0))});
        SetD(u_ ? bits : U(Opcode::Or, {U(Opcode::And, {R(24), ImmU(~(mask << at))}), bits}));
        return true;
    }
    bool R2p() {
        const u32 at = 8 * i_.Bits(76, 2), mask = i_.Bits(32, 7), v = R(24);
        for (u32 k = 0; k < 7; ++k) if (mask >> k & 1) SetPred(k, Cmp(I_Ne, U(Opcode::And, {v, ImmU(1u << (k + at))}), ImmU(0)));
        return true;
    }
    bool S2r() {
        const u32 sr = i_.Bits(72, 8);
        if (!u_) { Maxwell(i_.Bits(16, 8), 0, u64{sr} << 20); return Translator::S2r(); }
        if (sr == 0x21 || sr == 0x22 || sr == 0x23 || (sr >= 0x25 && sr <= 0x27) || sr == 0x11 || sr == 0x12) { // S2UR
            p_.specials.insert(sr);
            SetD(Emit(Opcode::GetSpecial, Type::U32, {}, sr));
            return true;
        }
        p_.notes.push_back("S2UR at " + Hex(offset_) + ": special register " + Hex(sr) + " read as 0");
        SetD(ImmU(0));
        return true;
    }
    bool Cs2r() {
        if (i_.Bits(72, 8) != 0xFF) p_.notes.push_back("CS2R at " + Hex(offset_) + ": special register " + Hex(i_.Bits(72, 8)) + " read as 0");
        SetD(ImmU(0));
        if (i_.Bit(80)) SetD(ImmU(0), 1);
        return true;
    }
    bool VoteOf() {
        const u32 mode = i_.Bits(72, 2), v = Pred(i_.Bits(87, 3), i_.Bit(90));
        if (mode == 3) return Unsupported("mode 3");
        if (Rd() != 255) SetD(Emit(Opcode::Ballot, Type::U32, {v}));
        if (i_.Bits(81, 3) != 7) SetP(81, Emit(Opcode::Vote, Type::U1, {v}, mode));
        return true;
    }
    // The threads that run together of which bit k of x is set.
    u32 WithBit(u32 x, u32 k) { return Emit(Opcode::Ballot, Type::U32, {Cmp(I_Ne, U(Opcode::And, {x, ImmU(1u << k)}), ImmU(0))}); }
    u32 Everyone() { return Emit(Opcode::Ballot, Type::U32, {ImmB(true)}); }
    bool ReduxOf() { // a value of every thread made one, bit by bit
        const u32 op = i_.Bits(78, 3), flip = op < 4 ? 0 : (i_.Bit(73) ? 0x80000000u : 0) ^ (op == 4 ? ~0u : 0); // (the least is the most of the others)
        if (op > 5) return Unsupported("operation " + std::to_string(op));
        u32 x = Reg(i_.Bits(24, 8)), out = ImmU(0), left = Everyone();
        const u32 all = left;
        if (flip) x = U(Opcode::Xor, {x, ImmU(flip)});
        for (u32 n = 0; n < 32; ++n) {
            const u32 k = 31 - n, with = WithBit(x, k), bit = ImmU(1u << k);
            if (op == 3) { out = U(Opcode::IAdd, {out, U(Opcode::Shl, {U(Opcode::Popc, {with}), ImmU(k)})}); continue; }
            u32 on;
            if (op == 0) on = Cmp(I_Eq, with, all);
            else if (op == 1) on = Cmp(I_Ne, with, ImmU(0));
            else if (op == 2) on = Cmp(I_Ne, U(Opcode::And, {U(Opcode::Popc, {with}), ImmU(1)}), ImmU(0));
            else {
                const u32 still = U(Opcode::And, {with, left});
                on = Cmp(I_Ne, still, ImmU(0));
                left = Sel(on, still, left);
            }
            out = U(Opcode::Or, {out, Sel(on, bit, ImmU(0))});
        }
        if (flip) out = U(Opcode::Xor, {out, ImmU(flip)});
        u_ = true;
        SetD(out);
        return true;
    }
    bool MatchOf() { // the threads with the same value (.ANY), or all of them if they all have it (.ALL)
        const bool any = i_.Bit(79);
        const u32 all = Everyone();
        u32 same = all;
        for (u32 word = 0; word < (i_.Bit(73) ? 2u : 1u); ++word) {
            const u32 x = RegAt(i_.Bits(24, 8), word);
            for (u32 k = 0; k < 32; ++k) {
                const u32 with = WithBit(x, k), mine = Cmp(I_Ne, U(Opcode::And, {x, ImmU(1u << k)}), ImmU(0));
                same = U(Opcode::And, {same, Sel(mine, with, U(Opcode::Xor, {with, all}))});
            }
        }
        if (any) { SetD(same); return true; }
        const u32 agree = Emit(Opcode::Vote, Type::U1, {Cmp(I_Eq, same, all)}, 0);
        SetD(Sel(agree, all, ImmU(0)));
        if (i_.Bits(81, 3) != 7) SetP(81, agree);
        return true;
    }
    bool ShflOf() {
        const u32 op = i_.Op();
        const bool lane_imm = op == 0x989 || op == 0xF89, bound_imm = op == 0x589 || op == 0xF89;
        Maxwell(i_.Bits(16, 8), i_.Bits(24, 8), u64{lane_imm ? i_.Bits(53, 5) : i_.Bits(32, 8)} << 20 | u64{lane_imm} << 28 | u64{bound_imm} << 29 | u64{i_.Bits(58, 2)} << 30 |
                (bound_imm ? u64{i_.Bits(40, 13)} << 34 : u64{i_.Bits(64, 8)} << 39) | u64{i_.Bits(81, 3)} << 48);
        return Shfl();
    }

    // ---- constant buffer loads ------------------------------------------------------------------------------
    void Loaded(u32 size, u32 word0, u32 word1, u32 addr) {
        if (size == 5) { SetD(word0); SetD(word1, 1); }
        else SetD(size == 4 ? word0 : SmallLoad(word0, addr, size >= 2, size % 2));
    }
    bool LoadConstant() {
        const u32 op = i_.Op(), size = i_.Bits(73, 3);
        if (size > 5) return Unsupported("size " + std::to_string(size));
        u32 slot = i_.Bits(54, 5), offset = i_.Bits(38, 16);
        if (op == 0x582 || (op == 0xAB9 && i_.Bit(91))) { // cx[UR][R + offset]
            u32 off = ImmU(offset);
            if (op == 0x582 && i_.Bits(64, 8) != 255) off = U(Opcode::IAdd, {off, R(64)});
            const auto a = Plus(DescriptorAddress(i_.Bits(24, 6)), off);
            const auto word = [&](u32 k) { const auto w = Offset4(a, k); return Emit(Opcode::GlobalLoad, Type::U32, {w.first, w.second}); };
            const u32 w0 = word(0);
            Loaded(size, w0, size == 5 ? word(1) : 0, a.first);
            return true;
        }
        const u32 mode = op == 0xB82 ? i_.Bits(78, 2) : 0;
        const bool uniform = op == 0xABB, none = op == 0xAB9 || i_.Bits(24, uniform ? 6 : 8) == (uniform ? 63u : 255u);
        const u32 index = none ? 0 : uniform ? UAt(24) : R(24);
        if (mode && !none) { // .IS and the like: the register's high half chooses the buffer
            if (slot >= 18) return Unsupported("an indexed constant buffer from " + std::to_string(slot) + " on");
            const u32 addr = U(Opcode::And, {U(Opcode::IAdd, {index, ImmU(offset)}), ImmU(0xFFFF)}), which = U(Opcode::ShrU, {index, ImmU(16)});
            for (u32 k = slot; k < CbufSlots(); ++k) p_.cbufs_used[k] = true;
            const auto word = [&](u32 a) { return Emit(Opcode::GetCbuf, Type::U32, {a, which}, slot); };
            Loaded(size, word(addr), size == 5 ? word(U(Opcode::IAdd, {addr, ImmU(4)})) : 0, addr);
            return true;
        }
        if (!Slot(slot, offset)) return false;
        p_.cbufs_used[slot] = true;
        const u32 off = ImmU(static_cast<u32>(static_cast<i32>(offset << 16) >> 16));
        const u32 addr = none ? ImmU(offset) : U(Opcode::IAdd, {index, off});
        const auto word = [&](u32 a) { return Emit(Opcode::GetCbuf, Type::U32, {a}, slot); };
        const u32 w0 = word(addr);
        Loaded(size, w0, size == 5 ? word(none ? ImmU(offset + 4) : U(Opcode::IAdd, {addr, ImmU(4)})) : 0, addr);
        return true;
    }

    // ---- memory -----------------------------------------------------------------------------------------------
    // [Ra(.64) + UR(.64) + offset]; with bit 76 the uniform pair is a descriptor of how the memory is cached, not an address.
    std::pair<u32, u32> Address(bool ra64, int ur_at, bool ur64, unsigned off_bits = 24) {
        const u32 ra = i_.Bits(24, 8), off = static_cast<u32>(static_cast<i32>(i_.Bits(40, off_bits) << (32 - off_bits)) >> (32 - off_bits));
        std::pair<u32, u32> a{ra == 255 ? ImmU(0) : Reg(ra), ra == 255 || !ra64 ? ImmU(0) : RegAt(ra, 1)};
        if (ur_at >= 0 && i_.Bits(static_cast<unsigned>(ur_at), 6) != 63) {
            const u32 lo = UAt(static_cast<unsigned>(ur_at)), hi = ur64 ? UAt(static_cast<unsigned>(ur_at), 1) : ImmU(0);
            if (ra == 255) a = {lo, hi};
            else { const auto s = Plus({lo, hi}, a.first); a = {s.first, U(Opcode::IAdd, {s.second, a.second})}; }
        }
        p_.uses_global = true;
        if (off) {
            const auto s = Plus(a, ImmU(off));
            a = {s.first, static_cast<i32>(off) < 0 ? U(Opcode::IAdd, {s.second, ImmU(~0u)}) : s.second};
        }
        return a;
    }
    bool Ldg() {
        const bool uniform = i_.Op() == 0x981;
        const u32 size = i_.Bits(73, 3), rd = i_.Bits(16, 8);
        if (size == 7) return Unsupported("size 7");
        const auto a = uniform ? Address(i_.Bit(90) || i_.Bit(76), i_.Bit(76) ? -1 : 32, i_.Bit(72)) : Address(i_.Bit(72), -1, false);
        const u32 n = size < 5 ? 1 : 1u << (size - 4);
        std::vector<u32> v;
        for (u32 k = 0; k < n; ++k) { const auto w = Offset4(a, k); v.push_back(Emit(Opcode::GlobalLoad, Type::U32, {w.first, w.second})); }
        if (size < 4) v[0] = SmallLoad(v[0], a.first, size >= 2, size % 2);
        for (u32 k = 0; k < n; ++k) SetReg(rd == 255 || rd + k >= 255 ? 255 : rd + k, v[k]);
        return true;
    }
    bool Stg() {
        const bool uniform = i_.Op() == 0x986;
        const u32 size = i_.Bits(73, 3), rs = i_.Bits(32, 8);
        if (size == 7) return Unsupported("size 7");
        const auto a = uniform ? Address(i_.Bit(90) || i_.Bit(76), i_.Bit(76) ? -1 : 64, i_.Bit(72)) : Address(i_.Bit(72), -1, false);
        if (size < 4) {
            const SmallStore s = Small(a.first, Reg(rs), size >= 2);
            Effect(Opcode::GlobalAtomic, Type::U32, {a.first, a.second, s.keep}, AtomAnd);
            Effect(Opcode::GlobalAtomic, Type::U32, {a.first, a.second, s.bits}, AtomOr);
            return true;
        }
        for (u32 k = 0; k < 1u << (size - 4); ++k) { const auto w = Offset4(a, k); Effect(Opcode::GlobalStore, Type::Void, {w.first, w.second, RegAt(rs, k)}); }
        return true;
    }
    bool AtomicOp(unsigned at, u32 bits, bool floats, u32& out) {
        const u32 op = i_.Bits(at, bits);
        if (floats) return op == 0 ? (out = AtomFAdd, true) : Unsupported("float atomic " + std::to_string(op));
        const u32 type = i_.Bits(73, 3);
        if (type > 1) return Unsupported("atomic of type " + std::to_string(type) + " (64 bits)");
        return AtomOp(op, type, out);
    }
    bool Atomg() { // ATOMG, RED
        const u32 op = i_.Op();
        const bool red = op == 0x98E || op == 0x9A6, floats = op == 0x9A3 || op == 0x9A6;
        u32 what = 0;
        const bool wide = red && !floats && (i_.Bits(73, 3) == 2 || i_.Bits(73, 3) == 3); // 64 bits, of which nothing is read back
        const u32 way = i_.Bits(87, 3);
        if (wide && way != 0 && (way < 5 || way > 7)) return Unsupported("a 64-bit atomic minimum or maximum");
        if (wide) { what = way == 0 ? AtomAdd : way == 5 ? AtomAnd : way == 6 ? AtomOr : AtomXor; }
        else if (!AtomicOp(87, red ? 3 : 4, floats, what)) return false;
        const auto a = op == 0x3A8 ? Address(i_.Bit(72), -1, false) : Address(i_.Bit(red ? 90 : 70) || i_.Bit(76), i_.Bit(76) ? -1 : 64, i_.Bit(72));
        const u32 old = Effect(Opcode::GlobalAtomic, Type::U32, {a.first, a.second, RegAt(i_.Bits(32, 8), 0)}, what);
        if (wide) { // its two halves one by one: a sum's carry goes on to the high one, so that all of them together come out right
            u32 high = RegAt(i_.Bits(32, 8), 1);
            if (what == AtomAdd) {
                const u32 low = RegAt(i_.Bits(32, 8), 0), sum = U(Opcode::IAdd, {old, low});
                high = U(Opcode::IAdd, {high, Emit(Opcode::Select, Type::U32, {Emit(Opcode::ICmp, Type::U1, {sum, low}, I_Lt), ImmU(1), ImmU(0)})});
            }
            const u32 lo = U(Opcode::IAdd, {a.first, ImmU(4)}); // (8-byte aligned: no carry)
            Effect(Opcode::GlobalAtomic, Type::U32, {lo, a.second, high}, what);
        }
        if (!red) SetD(old);
        return true;
    }
    bool AtomgCas() {
        if (i_.Bits(73, 3) > 1) return Unsupported("a 64-bit compare-and-swap");
        const auto a = Address(i_.Bit(72), -1, false);
        SetD(Effect(Opcode::GlobalAtomic, Type::U32, {a.first, a.second, RegAt(i_.Bits(32, 8), 0), RegAt(i_.Bits(64, 8), 0)}, AtomCas));
        return true;
    }
    u32 NearAddress(int ur_at, bool scaled) { // local and shared memory: Ra (times 1, 4, 8 or 16) + UR + offset
        u32 a = ImmU(static_cast<u32>(static_cast<i32>(i_.Bits(40, 24) << 8) >> 8));
        if (i_.Bits(24, 8) != 255) {
            u32 r = R(24);
            static constexpr u32 kShift[4] = {0, 2, 3, 4};
            if (scaled && i_.Bits(78, 2)) r = U(Opcode::Shl, {r, ImmU(kShift[i_.Bits(78, 2)])});
            a = U(Opcode::IAdd, {r, a});
        }
        if (ur_at >= 0 && i_.Bits(static_cast<unsigned>(ur_at), 6) != 63) a = U(Opcode::IAdd, {UAt(static_cast<unsigned>(ur_at)), a});
        return a;
    }
    bool Near(bool store, bool shared) {
        const u32 a = NearAddress(i_.Bit(91) ? (store ? 64 : 32) : -1, shared);
        Maxwell(store ? i_.Bits(32, 8) : i_.Bits(16, 8), 255, u64{i_.Bits(73, 3)} << 48);
        address_ = a;
        return shared ? (store ? Sts() : Lds()) : store ? Stl() : Ldl();
    }
    bool SharedAtomicOf() {
        if (!SharedCommon()) return false;
        const u32 a = NearAddress(i_.Bit(91) ? 64 : -1, true);
        u32 what;
        if (!AtomicOp(87, 4, false, what)) return false;
        SetD(Effect(Opcode::SharedAtomic, Type::U32, {a, RegAt(i_.Bits(32, 8), 0)}, what));
        return true;
    }
    // ATOMS.POPC.INC: the number of threads that come here is added; what was there goes nowhere (a fact from the Lichii engine).
    bool SharedCount() {
        if (!SharedCommon()) return false;
        if (i_.Bits(16, 8) != 255) return Unsupported("a count of threads with a result");
        Effect(Opcode::SharedAtomic, Type::U32, {NearAddress(-1, true), ImmU(1)}, AtomAdd);
        return true;
    }
    bool SharedCas() {
        if (!SharedCommon()) return false;
        if (i_.Bits(73, 3) > 1) return Unsupported("a 64-bit compare-and-swap");
        SetD(Effect(Opcode::SharedAtomic, Type::U32, {NearAddress(-1, true), RegAt(i_.Bits(32, 8), 0), RegAt(i_.Bits(64, 8), 0)}, AtomCas));
        return true;
    }

    // ---- attributes ------------------------------------------------------------------------------------------------
    bool Attribute(bool store) {
        const u32 address = i_.Bits(40, 10);
        if (store && address == 0x5C) return true; // a hint for each primitive (the shading rate): nothing reads it back
        Maxwell(store ? i_.Bits(32, 8) : i_.Bits(16, 8), i_.Bits(24, 8), u64{address} << 20 | u64{i_.Bit(76)} << 31 | u64{!store && i_.Bit(79)} << 32 |
                u64{store ? i_.Bits(64, 8) : i_.Bits(32, 8)} << 39 | u64{i_.Bits(74, 2)} << 47);
        return store ? Ast() : Ald();
    }
    bool AttributeAddress() { Maxwell(i_.Bits(16, 8), i_.Bits(24, 8), u64{i_.Bits(40, 11)} << 20 | u64{7} << 44); return Al2p(); }
    bool Interpolate() {
        if (Stage() != ShaderType::Pixel) return Unsupported("IPA outside a pixel shader");
        const u32 at = i_.Bits(64, 8) * 4, where = i_.Bits(76, 2), freq = i_.Bits(78, 2);
        if (where == 3 || freq == 3) return Unsupported("IPA of mode " + std::to_string(where) + ", " + std::to_string(freq));
        const u32 mode = freq == 1 ? 2 : freq == 2 ? 3 : 0, offset = where == 2 ? R(32) : 0;
        if (i_.Op() == 0x526 && i_.Bits(24, 6) != 63) { // an attribute that a uniform register chooses
            if (where == 2) return Unsupported("indexed IPA at an offset");
            std::vector<u32> from;
            for (u32 s = 0; s < kVaryingSlots; ++s) for (u32 c = 0; c < 4; ++c) if (hdr_->pixel_input_mode[s][c] != PixelImap::Unused) from.push_back(0x80 + 16 * s + 4 * c);
            SetD(IndexedLoad(from, U(Opcode::IAdd, {UAt(24), ImmU(at)}), [&](u32 a) { return PixelInput(a, mode, where, 0).value_or(ImmU(0)); }));
            return true;
        }
        const auto v = PixelInput(at, mode, where, offset);
        if (!v) return false;
        SetD(*v);
        return true;
    }
    bool PixelState() {
        if (!IsPixel()) return Unsupported("PIXLD outside a pixel shader");
        const u32 what = i_.Bits(78, 3);
        if (what != 1 && what != 3) return Unsupported("PIXLD of kind " + std::to_string(what));
        const u32 sr = what == 3 ? kSpecialSampleId : kSpecialCoverageMask;
        p_.specials.insert(sr);
        SetD(Emit(Opcode::GetSpecial, Type::U32, {}, sr));
        return true;
    }
    bool MeshProgram() const { return hdr_ && hdr_->mesh != ShaderHeader::Mesh::No; }
    // Task and mesh programs read what they are given and write what they hand on as memory. (What the fields are: found with
    // games by the Lichii engine; docs/research/ENGINE_IDEAS.md.)
    std::optional<u32> StageSpaceOf(bool store) {
        const u32 what = i_.Bits(76, 2);
        if (what != 3 && what != 0) { Unsupported(std::string(store ? "ISBEWR" : "ISBERD") + " of kind " + std::to_string(what)); return {}; }
        if (!store && !i_.Bit(79)) { if (what == 3) return StageIn; Unsupported("ISBERD of the map of what a program is given"); return {}; }
        if (hdr_->mesh == ShaderHeader::Mesh::Task && !what) { Unsupported("a task program's map"); return {}; }
        return what == 3 ? StageOut : StageMap;
    }
    u32 StageAddress() { const u32 off = i_.Bits(40, 24); return off ? U(Opcode::IAdd, {R(24), ImmU(off & 0x800000 ? off | 0xFF000000 : off)}) : R(24); }
    bool StageRead() {
        const auto space = StageSpaceOf(false);
        if (!space) return false;
        SetD(Emit(Opcode::StageLoad, Type::U32, {StageAddress()}, *space | (i_.Bit(75) ? 0u : u32{StageBytes})));
        return true;
    }
    bool StageWrite() {
        if (!MeshProgram()) return Unsupported("ISBEWR outside a task or mesh program");
        const auto space = StageSpaceOf(true);
        if (!space) return false;
        const bool bytes = !i_.Bit(75);
        if (bytes && *space != StageMap) return Unsupported("ISBEWR of a byte of an attribute");
        Effect(Opcode::StageStore, Type::Void, {StageAddress(), R(32)}, *space | (bytes ? u32{StageBytes} : 0u));
        return true;
    }
    bool VertexHandle() {
        if (MeshProgram()) return StageRead();
        if (Stage() != ShaderType::Geometry && !Tess()) return Unsupported("ISBERD outside a geometry or tessellation shader");
        if (i_.Bits(76, 2)) return Unsupported("ISBERD of kind " + std::to_string(i_.Bits(76, 2)));
        const u32 off = i_.Bits(40, 16);
        SetD(off ? U(Opcode::IAdd, {R(24), ImmU(off)}) : R(24)); // the handle of a vertex: modelled as its index
        return true;
    }
    bool Output() {
        if (Stage() != ShaderType::Geometry) return Unsupported("OUT outside a geometry shader");
        const u32 mode = i_.Bits(78, 2);
        if (!mode) return true; // .FINAL
        const auto stream = ConstValue(U(Wide32()));
        if (!stream || *stream) return Unsupported("a geometry output stream other than 0");
        if (mode & 1) Effect(Opcode::EmitVertex, Type::Void, {}, 0);
        if (mode & 2) Effect(Opcode::EndPrimitive, Type::Void, {}, 0);
        SetD(U(Opcode::IAdd, {R(24), ImmU(1)}));
        return true;
    }

    // ---- textures ------------------------------------------------------------------------------------------------------
    // The handle: a constant buffer word (xB6x), a uniform register (xF6x) or a register, the first of the second
    // operand (the others; TXD, TXQ: of the first).
    bool HandleOf(TexInfo& t, bool& in_register) {
        in_register = false;
        switch (i_.Bits(9, 3)) {
        case 5: { u32 slot = i_.Bits(54, 5), offset = i_.Bits(40, 14) * 4; if (!Slot(slot, offset)) return false; t.handle = CbufHandle(slot, offset); return true; }
        case 7: t.handle_value = UAt(40); return true;
        case 1: in_register = true; return true;
        default: return Unsupported("this form of a texture handle");
        }
    }
    bool Shape(TexInfo& t) {
        static constexpr struct { TexDim dim; bool array; } kDims[8] = {{TexDim::D1, false}, {TexDim::D2, false}, {TexDim::D3, false}, {TexDim::Cube, false}, {TexDim::D1, true}, {TexDim::D2, true}, {TexDim::D2, false}, {TexDim::Cube, true}};
        const u32 d = i_.Bits(61, 3);
        if (d == 6) return Unsupported("texture dimension 6");
        t.dim = kDims[d].dim; t.array = kDims[d].array;
        return true;
    }
    // The values in the two operands, one after another: `first` of them in the first, or (.SCR) half and half.
    std::vector<u32> Arguments(u32 count, u32 first) {
        const u32 a = i_.Bits(24, 8), b = i_.Bits(32, 8), in_a = i_.Bit(60) && count <= 4 ? (count + 1) / 2 : std::min(first, count);
        std::vector<u32> v;
        for (u32 k = 0; k < count; ++k) v.push_back(k < in_a ? RegAt(a, k) : RegAt(b, k - in_a));
        return v;
    }
    // The components in the mask, in order: two to the first register and the one after it, the others to the second
    // register; without one (RZ) all from the first on.
    void Results(const std::vector<u32>& all, bool half) {
        const u32 mask = i_.Bits(72, 4), rd = i_.Bits(16, 8), rd2 = i_.Bits(64, 8);
        std::vector<u32> v;
        for (u32 c = 0; c < 4; ++c) if (mask >> c & 1) v.push_back(all[c]);
        if (half) {
            std::vector<u32> packed;
            for (size_t k = 0; k < v.size(); k += 2) {
                const u32 lo = Emit(Opcode::F32ToHalf, Type::U32, {F(v[k])});
                packed.push_back(k + 1 < v.size() ? U(Opcode::Or, {lo, U(Opcode::Shl, {Emit(Opcode::F32ToHalf, Type::U32, {F(v[k + 1])}), ImmU(16)})}) : lo);
            }
            for (size_t k = 0; k < packed.size(); ++k) { const u32 r = k ? (rd2 != 255 ? rd2 : rd == 255 ? 255 : rd + 1) : rd; SetReg(r >= 255 ? 255 : r, packed[k]); }
            return;
        }
        for (size_t k = 0; k < v.size(); ++k) {
            const u32 base = k < 2 || rd2 == 255 ? rd : rd2, n = static_cast<u32>(k < 2 || rd2 == 255 ? k : k - 2);
            SetReg(base == 255 || base + n >= 255 ? 255 : base + n, v[k]);
        }
    }
    std::vector<u32> Components(u32 tex) { std::vector<u32> v; for (u32 c = 0; c < 4; ++c) v.push_back(i_.Bits(72, 4) >> c & 1 ? SampleComp(tex, c) : 0); return v; }
    void Fault() { SetP(81, ImmB(false)); } // every texel is there
    bool Texture() {
        TexInfo t;
        bool reg;
        if (!Shape(t) || !HandleOf(t, reg)) return false;
        const u32 lodm = i_.Bits(87, 3);
        if (lodm > 3 && lodm < 6) return Unsupported("LOD mode " + std::to_string(lodm) + " (a clamped level)");
        t.kind = TexKind::Sample;
        t.shadow = i_.Bit(78);
        t.lod = lodm == 0 ? TexLod::Implicit : lodm == 1 ? TexLod::Zero : (lodm & 3) == 2 ? TexLod::Bias : TexLod::Explicit;
        const bool aoffi = i_.Bit(76), has_lod = lodm > 1;
        if (aoffi && t.dim == TexDim::Cube) return Unsupported("texel offsets on a cube texture");
        const u32 nc = TexCoords(t.dim), first = nc + t.array;
        const auto v = Arguments(first + reg + has_lod + aoffi + t.shadow, first);
        size_t k = 0;
        std::optional<u32> layer, lod, offset, dref;
        std::vector<u32> coords;
        if (t.array) layer = v[k++];
        for (u32 c = 0; c < nc; ++c) coords.push_back(F(v[k++]));
        if (reg) SetHandle(t, v[k++]);
        if (has_lod) lod = F(v[k++]);
        if (aoffi) offset = v[k++];
        if (t.shadow) dref = v[k++];
        if (!TexCommon(t, i_.Bit(77), false)) return false;
        Results(Components(EmitTex(t, coords, layer, lod, dref, offset)), i_.Bit(79));
        Fault();
        return true;
    }
    bool FetchTexel() {
        TexInfo t;
        bool reg;
        if (!Shape(t) || !HandleOf(t, reg)) return false;
        const u32 lodm = i_.Bits(87, 3);
        if (lodm != 1 && lodm != 3) return Unsupported("LOD mode " + std::to_string(lodm));
        t.kind = TexKind::Fetch;
        t.lod = lodm == 3 ? TexLod::Explicit : TexLod::Zero;
        t.ms = i_.Bit(78);
        if (t.dim == TexDim::Cube) return Unsupported("fetch from a cube texture");
        if (t.ms && (t.dim != TexDim::D2 || lodm == 3)) return Unsupported("this multisample fetch");
        const bool aoffi = i_.Bit(76);
        const u32 nc = TexCoords(t.dim), first = nc + t.array;
        const auto v = Arguments(first + reg + (lodm == 3) + aoffi + t.ms, first);
        size_t k = 0;
        std::optional<u32> layer, lod, offset, sample;
        std::vector<u32> coords;
        if (t.array) layer = v[k++];
        for (u32 c = 0; c < nc; ++c) coords.push_back(U(v[k++]));
        if (reg) SetHandle(t, v[k++]);
        if (lodm == 3) lod = U(v[k++]);
        if (aoffi) offset = v[k++];
        if (t.ms) sample = v[k++];
        if (!TexCommon(t, false, false)) return false;
        Results(Components(EmitTex(t, coords, layer, lod, std::nullopt, offset, {}, sample)), i_.Bit(79));
        Fault();
        return true;
    }
    bool GatherTexels() {
        TexInfo t;
        bool reg;
        if (!Shape(t) || !HandleOf(t, reg)) return false;
        const u32 offsets = i_.Bits(76, 2);
        t.kind = TexKind::Gather;
        t.shadow = i_.Bit(78);
        t.gather_comp = static_cast<u8>(i_.Bits(87, 2));
        if (t.dim != TexDim::D2 && t.dim != TexDim::Cube) return Unsupported("gather from a 1D or 3D texture");
        if (offsets == 3 || (offsets && t.dim == TexDim::Cube)) return Unsupported("these texel offsets");
        const u32 nc = TexCoords(t.dim), first = nc + t.array;
        const auto v = Arguments(first + reg + offsets + t.shadow, first);
        size_t k = 0;
        std::optional<u32> layer, dref, offset;
        std::vector<u32> coords;
        if (t.array) layer = v[k++];
        for (u32 c = 0; c < nc; ++c) coords.push_back(F(v[k++]));
        if (reg) SetHandle(t, v[k++]);
        const size_t off = k;
        k += offsets;
        if (t.shadow) dref = v[k++];
        if (!TexCommon(t, i_.Bit(77), false)) return false;
        if (offsets == 2) { // four offsets, 8 bits for x and y each: the texel (0, 0) of a gather at each
            std::vector<u32> all;
            for (u32 c = 0; c < 4; ++c) {
                const u32 pair = U(v[off + c / 2]), at = c % 2 ? U(Opcode::ShrU, {pair, ImmU(16)}) : pair;
                all.push_back(Comp(EmitTex(t, coords, layer, std::nullopt, dref, at), 3));
            }
            Results(all, false);
        } else {
            if (offsets == 1) offset = v[off];
            Results(Components(EmitTex(t, coords, layer, std::nullopt, dref, offset)), i_.Bit(79) && !t.shadow);
        }
        Fault();
        return true;
    }
    bool GradientSample() {
        TexInfo t;
        bool reg;
        if (!Shape(t) || !HandleOf(t, reg)) return false;
        t.kind = TexKind::Sample;
        t.lod = TexLod::Grad;
        if (t.dim == TexDim::D3 || t.dim == TexDim::Cube) return Unsupported("TXD on a 3D or cube texture");
        const u32 ra = i_.Bits(24, 8), rb = i_.Bits(32, 8), nc = TexCoords(t.dim);
        const bool aoffi = i_.Bit(76);
        if (reg) SetHandle(t, RegAt(ra, 0));
        if (!TexCommon(t, false, false)) return false;
        std::vector<u32> coords, grads;
        for (u32 c = 0; c < nc; ++c) coords.push_back(F(RegAt(ra, reg + c)));
        std::optional<u32> layer, offset;
        if (t.array || aoffi) {
            const u32 w = RegAt(ra, reg + nc);
            if (t.array) layer = w;
            if (aoffi) offset = U(Opcode::ShrU, {w, ImmU(16)});
        }
        for (u32 c = 0; c < 2 * nc; ++c) grads.push_back(RegAt(rb, c));
        Results(Components(EmitTex(t, coords, layer, std::nullopt, std::nullopt, offset, grads)), i_.Bit(79));
        Fault();
        return true;
    }
    bool QueryTexture() {
        if (i_.Bits(62, 2)) return Unsupported("query " + std::to_string(i_.Bits(62, 2)) + " (only the dimensions are translated)");
        TexInfo t;
        bool reg;
        if (!HandleOf(t, reg)) return false;
        const u32 ra = i_.Bits(24, 8);
        t.kind = TexKind::QuerySize; t.lod = TexLod::Explicit; t.mask = static_cast<u8>(i_.Bits(72, 4));
        if (reg) SetHandle(t, RegAt(ra, 0));
        Results(Components(EmitTex(t, {}, std::nullopt, RegAt(ra, reg), std::nullopt)), false);
        return true;
    }
    bool QueryLevel() {
        if (!IsPixel()) return Unsupported("TMML outside a pixel program");
        TexInfo t;
        bool reg;
        if (!Shape(t) || !HandleOf(t, reg)) return false;
        if (i_.Bits(72, 4) & 12) return Unsupported("TMML results other than the two levels");
        t.kind = TexKind::QueryLod;
        const u32 nc = TexCoords(t.dim), first = nc + t.array;
        const auto v = Arguments(first + reg, first);
        std::vector<u32> coords;
        for (u32 c = 0; c < nc; ++c) coords.push_back(F(v[t.array + c]));
        if (reg) SetHandle(t, v[first]);
        if (!TexCommon(t, i_.Bit(77), false)) return false;
        const u32 q = EmitTex(t, coords, std::nullopt, std::nullopt, std::nullopt);
        std::vector<u32> all(4, 0);
        for (u32 c = 0; c < 2; ++c) if (i_.Bits(72, 4) >> c & 1) // 8.8 fixed point; Vulkan: the level read, then the computed one
            all[c] = Emit(Opcode::CvtFToS, Type::U32, {Emit(Opcode::FRound, Type::F32, {Emit(Opcode::FMul, Type::F32, {F(Comp(q, c ? 0 : 1)), ImmF(0x43800000u)})}, 0)});
        Results(all, false);
        return true;
    }

    // ---- storage images ---------------------------------------------------------------------------------------------------
    bool ImageHandle(bool in_register) {
        ImageUse u;
        if (in_register) u.handle_value = R(64);
        else if (i_.Bits(9, 3) == 7) u.handle_value = UAt(40);
        else { u32 slot = i_.Bits(54, 5), offset = i_.Bits(40, 14) * 4; if (!Slot(slot, offset)) return false; u.handle = CbufHandle(slot, offset); }
        image_handle_ = u;
        return true;
    }
    bool ImageAccessOf(bool store, bool raw, bool in_register) {
        if (!ImageHandle(in_register)) return false;
        Maxwell(i_.Bits(store ? 32 : 16, 8), i_.Bits(24, 8), (raw ? u64{i_.Bits(73, 3)} << 20 | u64{i_.Bit(72)} << 23 : u64{i_.Bits(72, 4)} << 20) | u64{i_.Bits(61, 3)} << 33 | u64{raw} << 52);
        const bool ok = store ? Sust() : Suld();
        if (ok && !store) Fault();
        return ok;
    }
    bool ImageAtomic(bool cas, bool red, bool in_register) {
        if (!ImageHandle(in_register)) return false;
        const u32 type = i_.Bits(73, 3);
        if (cas) Maxwell(i_.Bits(16, 8), i_.Bits(24, 8), u64{i_.Bits(32, 8)} << 20 | u64{i_.Bits(61, 3)} << 33 | u64{type} << 36 | u64{6} << 53);
        else Maxwell(red ? 255 : i_.Bits(16, 8), i_.Bits(24, 8), u64{i_.Bits(32, 8)} << 20 | u64{i_.Bits(87, red ? 3 : 4)} << 29 | u64{i_.Bits(61, 3)} << 33 | u64{type} << 36 | u64{3} << 53);
        return Suatom();
    }

    bool Two(u32 low) { // operations by the low nine bits, uniform ones by the ordinary ones' numbers
        switch (low) {
        case 0x02: return Mov();
        case 0x06: return VoteOf();
        case 0x07: return Select(false);
        case 0x08: return Select(true);
        case 0x09: return Fmnmx();
        case 0x0A: return Fset();
        case 0x0B: return Fsetp();
        case 0x0C: return Isetp();
        case 0x10: return Iadd3();
        case 0x11: return Lea();
        case 0x12: return Lop3();
        case 0x13: return Iabs();
        case 0x16: return Prmt();
        case 0x17: return Imnmx();
        case 0x19: return Shf();
        case 0x1A: return Sgxt();
        case 0x1B: return Bmsk();
        case 0x1C: return Plop3();
        case 0x20: return Fmul();
        case 0x21: return Fadd();
        case 0x23: return Ffma();
        case 0x24: return Imad();
        case 0x25: return ImadWide(false);
        case 0x27: return ImadWide(true);
        case 0x28: return Dmul();
        case 0x29: return Dadd();
        case 0x2A: return Dsetp();
        case 0x2B: return Dfma();
        case 0x30: return Hadd2();
        case 0x31: return Hfma2();
        case 0x32: return Hmul2();
        case 0x33: return Hset2(false);
        case 0x34: return Hset2(true);
        case 0x3B: case 0x3C: return Unsupported("a matrix instruction, not translated yet"); // LDSM, HMMA: Compute::NetworkStandIn looks for these words
        case 0x3E: return F2fp();
        case 0x40: return Hmnmx2();
        case 0x43: return F2ip();
        case 0x45: return I2fp();
        case 0x100: return Flo();
        case 0x101: return Brev();
        case 0x102: return FchkDivide();
        case 0x104: case 0x110: return ConvertF2f();
        case 0x105: case 0x111: return ConvertF2i();
        case 0x106: case 0x112: return ConvertI2f();
        case 0x107: case 0x113: return Frnd();
        case 0x108: return Mufu();
        case 0x109: return Popc();
        case 0x124: return Output();
        case 0x160: case 0x161: return Texture();
        case 0x163: case 0x164: return GatherTexels();
        case 0x166: case 0x167: return FetchTexel();
        case 0x169: case 0x16A: return QueryLevel();
        case 0x16C: case 0x16D: return GradientSample();
        case 0x16F: case 0x170: return QueryTexture();
        default: return Unsupported("not translated yet (operation " + Hex(i_.Op()) + ")");
        }
    }
    bool One() {
        const u32 op = i_.Op(), low = op & 0x1FF;
        switch (op) {
        case 0x918: case 0x91A: case 0x98F: case 0x9AF: case 0x9AB: return true;            // NOP, DEPBAR, CCTL, LDGDEPBAR, ERRBAR: nothing to wait for, memory is coherent
        case 0x941: case 0x942: case 0x945: case 0x948: case 0x348: case 0x356: case 0xF55: case 0xF56: case 0x15D: case 0x95D: return true; // where a warp's threads meet again
        case 0x355: SetD(ImmU(0)); return true;                                               // BMOV Rd, B: the barrier's threads, which only BMOV B, Rs takes back
        case 0x34E: p_.notes.push_back("LEPC at " + Hex(offset_) + ": the program's address read as 0"); SetD(ImmU(0)); SetD(ImmU(0), 1); return true;
        case 0x803: case 0x883: return P2r();
        case 0x804: return R2p();
        case 0x805: return Cs2r();
        case 0x919: case 0x9C3: return S2r();
        case 0x80D: SetP(81, ImmB(false)); SetP(84, ImmB(false)); return true;             // CSMTEST (coarse shading's state: none)
        case 0x3C2: u_ = true; SetD(Reg(i_.Bits(24, 8))); return true;                    // R2UR: the first thread's value; a program that lets others differ asks again for each
        case 0xB82: case 0x582: case 0xAB9: case 0xABB: return LoadConstant();
        case 0x3C4: return ReduxOf();
        case 0x3A1: return MatchOf();
        case 0x822: return Fswzadd();
        case 0x389: case 0x589: case 0x989: case 0xF89: return ShflOf();
        case 0x992: Emit(Opcode::MemoryBarrier, Type::Void, {}, i_.Bits(76, 3) ? 1 : 0); return true;
        case 0xB1D:
            if (hdr_ && Stage() != ShaderType::TessellationInit && !MeshProgram()) return Unsupported("BAR outside a tessellation control or compute shader");
            if (guard_) return Unsupported("predicated BAR");
            Emit(Opcode::Barrier, Type::Void, {});
            return true;
        case 0x920: return AttributeAddress();
        case 0x321: return Attribute(false);
        case 0x322: return Attribute(true);
        case 0x923: return VertexHandle();
        case 0x927: return StageWrite();
        case 0x925: return PixelState();
        case 0x326: case 0x526: return Interpolate();
        case 0x381: case 0x981: return Ldg();
        case 0x386: case 0x986: return Stg();
        case 0x983: return Near(false, false);
        case 0x387: case 0x987: return Near(true, false);
        case 0x984: return Near(false, true);
        case 0x388: case 0x988: return Near(true, true);
        case 0x3A8: case 0x9A8: case 0x9A3: case 0x98E: case 0x9A6: return Atomg();
        case 0x3A9: return AtomgCas();
        case 0x38C: case 0x98C: return SharedAtomicOf();
        case 0x38D: return SharedCas();
        case 0xF8C: return SharedCount();
        case 0x998: return ImageAccessOf(false, false, true);
        case 0x99A: return ImageAccessOf(false, true, true);
        case 0x99C: return ImageAccessOf(true, false, true);
        case 0x99E: return ImageAccessOf(true, true, true);
        case 0xB97: case 0xF97: return ImageAccessOf(false, false, false);
        case 0xB99: case 0xF99: return ImageAccessOf(false, true, false);
        case 0xB9B: case 0xF9B: return ImageAccessOf(true, false, false);
        case 0xB9D: case 0xF9D: return ImageAccessOf(true, true, false);
        case 0x394: return ImageAtomic(false, false, true);
        case 0x396: return ImageAtomic(true, false, true);
        case 0x593: return ImageAtomic(false, false, false);
        case 0x595: return ImageAtomic(true, false, false);
        case 0x3A0: return ImageAtomic(false, true, true);
        case 0x59F: return ImageAtomic(false, true, false);
        default: break;
        }
        if (u_) {
            static const std::map<u32, u32> same = {{0x82, 0x02}, {0x85, 0x17}, {0x86, 0x06}, {0x87, 0x07}, {0x8C, 0x0C}, {0x90, 0x10}, {0x91, 0x11}, {0x92, 0x12}, {0x96, 0x16}, {0x99, 0x19}, {0x9A, 0x1A}, {0x9B, 0x1B}, {0x9C, 0x1C},
                                                     {0xA4, 0x24}, {0xA5, 0x25}, {0xA7, 0x27}, {0xBA, 0x3E}, {0xBD, 0x100}, {0xBE, 0x101}, {0xBF, 0x109}};
            const auto it = same.find(low);
            return it == same.end() ? Unsupported("not translated yet (operation " + Hex(i_.Op()) + ")") : Two(it->second);
        }
        return Form() ? Two(low) : Unsupported("not translated yet (operation " + Hex(i_.Op()) + ")");
    }
};

} // namespace

void TranslateAmpere(ir::Program& p, const Cfg& cfg, const CodeReader& read, const ShaderHeader* header, u32 local_bytes, u32 shared_bytes, const ImageShapes& images) {
    Ampere(p, header, local_bytes, shared_bytes, images).Run(cfg, read);
}

} // namespace nexus::gpu::shader
