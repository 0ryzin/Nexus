// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Maxwell to IR translation (see translate.h). Original NEXUS code.
//
// Modifier bit positions are hardware encoding facts, checked against envydis's descriptions of
// the same instructions (docs/stage2/SHADERS.md, "Instruction coverage").
#include "gpu/shader/translate.h"

#include <cstdio>
#include <optional>

namespace nexus::gpu::shader {

using namespace ir;

namespace {

std::string Hex(u64 v) { char b[24]; std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v)); return b; }

class Translator {
public:
    Translator(Program& p) : p_(p) {}

    // ---- emission ------------------------------------------------------------------------------
    u32 Emit(Opcode op, Type t, std::initializer_list<u32> args = {}, u32 imm = 0) {
        Inst in;
        in.op = op;
        in.type = t;
        in.imm = imm;
        in.guest_offset = offset_;
        for (u32 a : args) in.args[in.nargs++] = a;
        p_.insts.push_back(in);
        const u32 id = static_cast<u32>(p_.insts.size() - 1);
        block_->code.push_back(id);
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
        p_.regs_used[r] = true;
        return Emit(Opcode::GetReg, Type::U32, {}, r);
    }
    u32 Pred(u32 pr, bool neg = false) {
        u32 v;
        if (pr == 7) v = ImmB(true);
        else { p_.preds_used[pr] = true; v = Emit(Opcode::GetPred, Type::U1, {}, pr); }
        return neg ? Emit(Opcode::LNot, Type::U1, {v}) : v;
    }
    // Writes honour the instruction's guard: under a guard the old value is kept when it fails.
    void SetReg(u32 r, u32 v) {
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
    u32 Cbuf(u32 index, u32 offset) {
        p_.cbufs_used[index] = true;
        return Emit(Opcode::GetCbuf, Type::U32, {ImmU(offset)}, index);
    }

    // ---- reporting --------------------------------------------------------------------------
    bool Unsupported(const std::string& what) {
        p_.unsupported.push_back({offset_, insn_.raw, std::string(OpName(insn_.op)) + " at " + Hex(offset_) + ": " + what});
        return false;
    }
    bool RejectBit(unsigned bit, const char* what) { return insn_.Bit(bit) ? Unsupported(what) : true; }
    void Ftz(unsigned bit) {
        if (insn_.Bit(bit)) p_.notes.push_back(std::string(OpName(insn_.op)) + " at " + Hex(offset_) + ": flush-to-zero not applied (denormals kept)");
    }

    // ---- operands -----------------------------------------------------------------------------
    // Second source of the two-source forms: register, constant buffer, or immediate.
    u32 SrcB(bool is_float) {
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
        return r == 0 ? true : Unsupported(std::string("rounding mode ") + names[r]);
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
        if (m == 2) return Unsupported("FMZ (zero times anything is zero) multiply");
        if (m == 3) return Unsupported("multiply mode 3");
        if (m == 1) Ftz(lo);
        return true;
    }
    bool Fmul() {
        if (!RejectBit(47, "condition-code write") || !RoundingDefault(39) || !FmulMode(44)) return false;
        if (insn_.Bits(41, 3)) return Unsupported("result scale (D2..M2)");
        const u32 a = F(Reg(insn_.ra));
        const u32 b = FMod(SrcB(true), false, insn_.Bit(48));
        SetReg(insn_.rd, Sat(Emit(Opcode::FMul, Type::F32, {a, b}), insn_.Bit(50)));
        return true;
    }
    bool Fmul32i() {
        if (!RejectBit(52, "condition-code write") || !FmulMode(53)) return false;
        const u32 a = F(Reg(insn_.ra));
        SetReg(insn_.rd, Sat(Emit(Opcode::FMul, Type::F32, {a, ImmF(insn_.imm)}), insn_.Bit(55)));
        return true;
    }
    bool Ffma() {
        if (!RejectBit(47, "condition-code write") || !RoundingDefault(51) || !FmulMode(53)) return false;
        const u32 a = F(Reg(insn_.ra));
        const u32 b = FMod(SrcBofFma(), false, insn_.Bit(48));
        const u32 c = FMod(SrcC(), false, insn_.Bit(49));
        SetReg(insn_.rd, Sat(Emit(Opcode::FFma, Type::F32, {a, b, c}), insn_.Bit(50)));
        return true;
    }
    bool Ffma32i() {
        if (!RejectBit(52, "condition-code write") || !FmulMode(53)) return false;
        const u32 a = FMod(Reg(insn_.ra), false, insn_.Bit(56));
        const u32 c = FMod(Reg(insn_.rd), false, insn_.Bit(57)); // the addend is the destination register
        SetReg(insn_.rd, Sat(Emit(Opcode::FFma, Type::F32, {a, ImmF(insn_.imm), c}), insn_.Bit(55)));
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
        case 0: case 1: case 2:
            return Unsupported(fn == 2 ? "EX2 (its input range reduction by RRO is not modelled yet)" : "SIN/COS (their input range reduction by RRO is not modelled yet)");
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
        if (!RejectBit(43, "extended (.X) comparison")) return false;
        const u32 bop = insn_.Bits(45, 2);
        if (bop == 3) return Unsupported("combining operation 3");
        const u32 a = Reg(insn_.ra);
        const u32 b = SrcB(false);
        const u32 cond = insn_.Bits(49, 3) | (insn_.Bit(48) ? static_cast<u32>(kIcmpSigned) : 0u);
        Setp(Emit(Opcode::ICmp, Type::U1, {a, b}, cond), bop);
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
    bool Iadd() {
        if (!RejectBit(47, "condition-code write") || !RejectBit(43, "extended (.X) add") || !RejectBit(50, "saturation")) return false;
        if (insn_.Bit(48) && insn_.Bit(49)) return Unsupported("both operands negated (.PO)");
        u32 a = Reg(insn_.ra), b = SrcB(false);
        if (insn_.Bit(49)) a = Emit(Opcode::INeg, Type::U32, {a});
        if (insn_.Bit(48)) b = Emit(Opcode::INeg, Type::U32, {b});
        SetReg(insn_.rd, Emit(Opcode::IAdd, Type::U32, {a, b}));
        return true;
    }
    bool Iadd32i() {
        if (((insn_.raw >> 55) & 0x1FF) == 0x3B) return Unsupported("plus one (.PO) form"); // 0x1D80 encoding
        if (!RejectBit(52, "condition-code write") || !RejectBit(53, "extended (.X) add") || !RejectBit(54, "saturation")) return false;
        u32 a = Reg(insn_.ra);
        if (insn_.Bit(56)) a = Emit(Opcode::INeg, Type::U32, {a});
        SetReg(insn_.rd, Emit(Opcode::IAdd, Type::U32, {a, ImmU(insn_.imm)}));
        return true;
    }
    bool Mov() {
        if (insn_.Bits(39, 4) != 0xF) return Unsupported("lane mask other than all four");
        SetReg(insn_.rd, SrcB(false));
        return true;
    }
    bool Mov32i() {
        if (insn_.Bits(12, 4) != 0xF) return Unsupported("lane mask other than all four");
        SetReg(insn_.rd, ImmU(insn_.imm));
        return true;
    }
    bool Sel() {
        const u32 c = Pred(insn_.Bits(39, 3), insn_.Bit(42));
        const u32 a = Reg(insn_.ra), b = SrcB(false);
        SetReg(insn_.rd, Emit(Opcode::Select, Type::U32, {c, a, b}));
        return true;
    }
    bool Lop32i() {
        if (!RejectBit(52, "condition-code write") || !RejectBit(57, "extended (.X)")) return false;
        u32 a = Reg(insn_.ra), b = ImmU(insn_.imm);
        if (insn_.Bit(55)) a = Emit(Opcode::Not, Type::U32, {a});
        if (insn_.Bit(56)) b = Emit(Opcode::Not, Type::U32, {b});
        const u32 op = insn_.Bits(53, 2);
        const u32 r = op == 3 ? b : Emit(op == 0 ? Opcode::And : op == 1 ? Opcode::Or : Opcode::Xor, Type::U32, {a, b});
        SetReg(insn_.rd, r);
        return true;
    }

    bool One() {
        switch (insn_.op) {
        case Op::NOP: return true;
        case Op::FADD: return Fadd();
        case Op::FADD32I: return Fadd32i();
        case Op::FMUL: return Fmul();
        case Op::FMUL32I: return Fmul32i();
        case Op::FFMA: return Ffma();
        case Op::FFMA32I: return Ffma32i();
        case Op::FMNMX: return Fmnmx();
        case Op::MUFU: return Mufu();
        case Op::FSETP: return Fsetp();
        case Op::ISETP: return Isetp();
        case Op::IADD: return Iadd();
        case Op::IADD32I: return Iadd32i();
        case Op::MOV: return Mov();
        case Op::MOV32I: return Mov32i();
        case Op::SEL: return Sel();
        case Op::LOP32I: return Lop32i();
        default: return Unsupported("not translated yet");
        }
    }

    void Run(const Cfg& cfg, const CodeReader& read) {
        for (const shader::Block& b : cfg.blocks) {
            p_.blocks.push_back({});
            block_ = &p_.blocks.back();
            block_->begin = b.begin;
            block_->end = b.end_kind;
            block_->target = b.target;
            block_->fallthrough = b.fallthrough;
            const bool has_end_insn = b.end_kind != shader::Block::End::Fallthrough;
            for (size_t k = 0; k < b.insns.size(); ++k) {
                offset_ = b.insns[k];
                u64 w = 0;
                read(offset_, w);
                insn_ = Decode(w);
                if (insn_.pred == 7 && insn_.pred_not) continue; // never executes
                if (has_end_insn && k + 1 == b.insns.size()) break; // the block's end, below
                if (insn_.op == Op::SSY || insn_.op == Op::PBK) continue; // resolved by the control-flow analysis
                guard_.reset();
                if (insn_.pred != 7) guard_ = Pred(insn_.pred, insn_.pred_not);
                One();
            }
            guard_.reset();
            switch (b.end_kind) {
            case shader::Block::End::CondJump: case shader::Block::End::CondExit: case shader::Block::End::CondKill:
                offset_ = b.insns.back();
                block_->cond = Pred(b.pred, b.pred_not);
                break;
            default: break;
            }
        }
    }

private:
    Program& p_;
    ir::Block* block_ = nullptr;
    u32 offset_ = 0;
    Insn insn_;
    std::optional<u32> guard_;
};

} // namespace

ir::Program Translate(const Cfg& cfg, const CodeReader& read) {
    Program p;
    if (!cfg.error.empty()) {
        p.unsupported.push_back({cfg.error_offset, 0, "control flow: " + cfg.error});
        return p;
    }
    Translator(p).Run(cfg, read);
    return p;
}

} // namespace nexus::gpu::shader
