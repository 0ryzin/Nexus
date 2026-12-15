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
    Translator(Program& p, const ShaderHeader* hdr = nullptr) : p_(p), hdr_(hdr) {}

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

    // ---- attributes and constant buffers -------------------------------------------------------
    ShaderType Stage() const { return hdr_ ? hdr_->shader_type : ShaderType::Invalid; }
    static bool Generic(u32 a) { return a >= 0x80 && a < 0x280; }
    u32 Input(u32 addr, u32 mode, Type t) {
        auto [it, fresh] = p_.inputs.emplace(addr, mode);
        if (!fresh && it->second != mode) { Unsupported("attribute " + Hex(addr) + " read with two interpolation modes"); }
        return Emit(Opcode::GetInput, t, {}, addr, mode);
    }
    bool AttributeCommon(bool store) {
        if (insn_.ra != 255) return Unsupported("indexed attribute access");
        if (insn_.Bit(31)) return Unsupported("patch attributes");
        if (!store && insn_.Bit(32)) return Unsupported("reading output attributes");
        if (insn_.Bits(39, 8) != 255) return Unsupported("vertex-select register (tessellation, geometry)"); // (no operand form: read the field)
        if (insn_.Bits(20, 10) % 4) return Unsupported("unaligned attribute address");
        return true;
    }
    bool Ald() {
        if (Stage() != ShaderType::Vertex) return Unsupported("ALD outside a vertex shader is not translated yet");
        if (!AttributeCommon(false)) return false;
        const u32 n = insn_.Bits(47, 2) + 1, base = insn_.Bits(20, 10);
        for (u32 k = 0; k < n; ++k) {
            const u32 a = base + 4 * k;
            if (!Generic(a) && a != 0x2F8 && a != 0x2FC) return Unsupported("vertex input attribute " + Hex(a));
        }
        for (u32 k = 0; k < n; ++k) {
            const u32 v = Input(base + 4 * k, InRaw, Type::U32);
            if (insn_.rd != 255) SetReg(insn_.rd + k <= 254 ? insn_.rd + k : 255, v);
        }
        return true;
    }
    bool Ast() {
        if (Stage() != ShaderType::Vertex) return Unsupported("AST outside a vertex shader is not translated yet");
        if (!AttributeCommon(true)) return false;
        if (guard_) return Unsupported("predicated attribute store");
        const u32 n = insn_.Bits(47, 2) + 1, base = insn_.Bits(20, 10);
        for (u32 k = 0; k < n; ++k) {
            const u32 a = base + 4 * k;
            if (!Generic(a) && !(a >= 0x6C && a < 0x80) && !(a >= 0x2C0 && a < 0x2E0))
                return Unsupported("vertex output attribute " + Hex(a));
        }
        for (u32 k = 0; k < n; ++k) {
            const u32 r = insn_.rd == 255 ? 255 : insn_.rd + k;
            p_.outputs.insert(base + 4 * k);
            Emit(Opcode::SetOutput, Type::Void, {Reg(r <= 254 ? r : 255)}, base + 4 * k);
        }
        return true;
    }
    bool Ipa() {
        if (Stage() != ShaderType::Pixel) return Unsupported("IPA outside a pixel shader");
        if (insn_.Bit(38)) return Unsupported("indexed IPA");
        const u32 mode = insn_.Bits(54, 2), sample = insn_.Bits(52, 2);
        if (mode == 3) return Unsupported("IPA.SC mode");
        if (sample == 2) return Unsupported("IPA at an offset");
        if (sample == 3) return Unsupported("IPA sample mode 3");
        if (insn_.Bits(47, 3) != 7 || insn_.Bit(50)) return Unsupported("IPA with a predicate operand other than PT");
        const u32 addr = insn_.Bits(28, 10);
        const u32 centroid = sample == 1 ? InCentroid : 0;
        u32 v;
        if (addr >= 0x70 && addr < 0x80 && addr % 4 == 0) {
            v = Input(addr, InFragCoord, Type::F32);
        } else if (Generic(addr) && addr % 4 == 0) {
            const u32 slot = (addr - 0x80) / 16, comp = (addr % 16) / 4;
            const PixelImap m = hdr_->pixel_input_mode[slot][comp];
            if (mode == 2 || m == PixelImap::Constant) {
                v = F(Input(addr, InRaw, Type::U32));
            } else if (m == PixelImap::Perspective) {
                // Maxwell interpolates attribute / w linearly in screen space (programs multiply by
                // w themselves): the perspective-correct value times FragCoord.w (= 1/w)
                const u32 pc = Input(addr, InPerspective | centroid, Type::F32);
                v = Emit(Opcode::FMul, Type::F32, {pc, Input(0x7C, InFragCoord, Type::F32)});
            } else if (m == PixelImap::ScreenLinear) {
                v = Input(addr, InScreenLinear | centroid, Type::F32);
            } else {
                return Unsupported("IPA of attribute " + Hex(addr) + ", which the header does not declare");
            }
        } else {
            return Unsupported("pixel input attribute " + Hex(addr));
        }
        if (mode == 1) v = Emit(Opcode::FMul, Type::F32, {v, F(Reg(insn_.Bits(20, 8)))}); // multiply mode (multiplier in bits 20..27)
        SetReg(insn_.rd, Sat(v, insn_.Bit(51)));
        return true;
    }
    bool Ldc() {
        if (insn_.Bits(44, 2)) return Unsupported("LDC addressing mode " + std::to_string(insn_.Bits(44, 2)));
        const u32 size = insn_.Bits(48, 3);
        if (size > 5) return Unsupported("LDC size " + std::to_string(size));
        const u32 index = insn_.Bits(36, 5);
        const u32 off = static_cast<u32>(static_cast<i32>(insn_.Bits(20, 16) << 16) >> 16);
        u32 addr = ImmU(off);
        if (insn_.ra != 255) addr = Emit(Opcode::IAdd, Type::U32, {Reg(insn_.ra), addr});
        p_.cbufs_used[index] = true;
        auto word = [&](u32 a) { return Emit(Opcode::GetCbuf, Type::U32, {a}, index); };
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
        case Op::ALD: return Ald();
        case Op::AST: return Ast();
        case Op::IPA: return Ipa();
        case Op::LDC: return Ldc();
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
            if ((b.end_kind == shader::Block::End::Kill || b.end_kind == shader::Block::End::CondKill) && hdr_ &&
                hdr_->shader_type != ShaderType::Pixel) {
                offset_ = b.insns.back();
                insn_ = Insn{};
                insn_.op = Op::KIL;
                Unsupported("KIL outside a pixel shader");
            }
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
    const ShaderHeader* hdr_;
    ir::Block* block_ = nullptr;
    u32 offset_ = 0;
    Insn insn_;
    std::optional<u32> guard_;
};

} // namespace

ir::Program Translate(const Cfg& cfg, const CodeReader& read, const ShaderHeader& header) {
    Program p;
    p.has_header = true;
    p.header = header;
    auto refuse = [&](const std::string& why) { p.unsupported.push_back({0, 0, "shader header: " + why}); return p; };
    if (header.shader_type != ShaderType::Vertex && header.shader_type != ShaderType::Pixel)
        return refuse("stage " + std::to_string(static_cast<int>(header.shader_type)) + " (tessellation, geometry) is not translated yet");
    if (header.shader_type == ShaderType::Pixel) {
        for (auto& t : p.color_reg) t.fill(-1);
        int next = 0;
        for (u32 t = 0; t < 8; ++t) {
            const u8 m = header.omap_target[t];
            if (m == 0) continue;
            if (m != 0xF) return refuse("render target " + std::to_string(t) + " with a partial component mask (register packing unconfirmed)");
            for (u32 c = 0; c < 4; ++c) { p.color_reg[t][c] = next; p.regs_used[next] = true; ++next; }
        }
        if (header.omap_sample_mask) { p.sample_mask_reg = next; p.regs_used[next] = true; ++next; }
        if (header.omap_depth) return refuse("depth output (its register is unconfirmed)");
    }
    if (!cfg.error.empty()) {
        p.unsupported.push_back({cfg.error_offset, 0, "control flow: " + cfg.error});
        return p;
    }
    Translator(p, &p.header).Run(cfg, read);
    return p;
}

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
