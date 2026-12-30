// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS x86-64 encoder (see x64_emit.h).
#include "jit/x64_emit.h"

#include <cstdio>
#include <cstdlib>

namespace nexus::jit::x64 {

void Emitter::Rex(bool w, unsigned reg, unsigned base, bool force) {
    const u8 r = static_cast<u8>(0x40 | (w ? 8 : 0) | ((reg & 8) ? 4 : 0) | ((base & 8) ? 1 : 0));
    if (r != 0x40 || force) B(r);
}

void Emitter::RexM(bool w, unsigned reg, const Mem& m, bool force) {
    const u8 r = static_cast<u8>(0x40 | (w ? 8 : 0) | ((reg & 8) ? 4 : 0) | ((m.index & 8) ? 2 : 0) | ((m.base & 8) ? 1 : 0));
    if (r != 0x40 || force) B(r);
}

void Emitter::ModMem(unsigned reg, Mem m) {
    const unsigned b = m.base & 7;
    unsigned mod;
    if (m.disp == 0 && b != 5) mod = 0;
    else if (m.disp >= -128 && m.disp <= 127) mod = 1;
    else mod = 2;
    const bool sib = b == 4 || m.index != RSP; // (a base of RSP or R12 needs one; index 4 = none)
    B(static_cast<u8>((mod << 6) | ((reg & 7) << 3) | (sib ? 4 : b)));
    if (sib) B(static_cast<u8>(m.scale << 6 | (m.index & 7) << 3 | b));
    if (mod == 1) B(static_cast<u8>(static_cast<i8>(m.disp)));
    else if (mod == 2) D32(static_cast<u32>(m.disp));
}

void Emitter::MovRR(Reg d, Reg s, bool w) { Rex(w, s, d); B(0x89); ModRR(s, d); }

void Emitter::MovRI(Reg d, u64 imm) {
    if (imm <= 0xFFFFFFFFull) { Rex(false, 0, d); B(static_cast<u8>(0xB8 | (d & 7))); D32(static_cast<u32>(imm)); return; }
    if (static_cast<i64>(imm) >= INT32_MIN && static_cast<i64>(imm) <= INT32_MAX) { Rex(true, 0, d); B(0xC7); ModRR(0, d); D32(static_cast<u32>(imm)); return; }
    Rex(true, 0, d); B(static_cast<u8>(0xB8 | (d & 7)));
    for (int i = 0; i < 8; ++i) B(static_cast<u8>(imm >> (8 * i)));
}

void Emitter::Load(Reg d, Mem m, unsigned bytes) {
    switch (bytes) {
    case 1: RexM(false, d, m); B(0x0F); B(0xB6); break; // movzx r32, byte
    case 2: RexM(false, d, m); B(0x0F); B(0xB7); break; // movzx r32, word
    case 4: RexM(false, d, m); B(0x8B); break;
    default: RexM(true, d, m); B(0x8B); break;
    }
    ModMem(d, m);
}

void Emitter::LoadSx(Reg d, Mem m, unsigned bytes) {
    RexM(true, d, m);
    if (bytes == 1) { B(0x0F); B(0xBE); }
    else if (bytes == 2) { B(0x0F); B(0xBF); }
    else B(0x63); // movsxd
    ModMem(d, m);
}

void Emitter::Store(Mem m, Reg s, unsigned bytes) {
    switch (bytes) {
    case 1: RexM(false, s, m, s >= 4); B(0x88); break;
    case 2: B(0x66); RexM(false, s, m); B(0x89); break;
    case 4: RexM(false, s, m); B(0x89); break;
    default: RexM(true, s, m); B(0x89); break;
    }
    ModMem(s, m);
}

void Emitter::LockCmpxchg(Mem m, Reg s, unsigned bytes) {
    if (bytes == 2) B(0x66);
    B(0xF0);
    RexM(bytes == 8, s, m, bytes == 1 && s >= 4);
    B(0x0F);
    B(bytes == 1 ? 0xB0 : 0xB1);
    ModMem(s, m);
}

void Emitter::LockXadd(Mem m, Reg s, unsigned bytes) {
    if (bytes == 2) B(0x66);
    B(0xF0);
    RexM(bytes == 8, s, m, bytes == 1 && s >= 4);
    B(0x0F);
    B(bytes == 1 ? 0xC0 : 0xC1);
    ModMem(s, m);
}
void Emitter::Xchg(Mem m, Reg s, unsigned bytes) {
    if (bytes == 2) B(0x66);
    RexM(bytes == 8, s, m, bytes == 1 && s >= 4);
    B(bytes == 1 ? 0x86 : 0x87);
    ModMem(s, m);
}

void Emitter::StoreImm32(Mem m, i32 imm, unsigned bytes) {
    RexM(bytes == 8, 0, m);
    B(0xC7);
    ModMem(0, m);
    D32(static_cast<u32>(imm));
}

void Emitter::Lea(Reg d, Mem m) { RexM(true, d, m); B(0x8D); ModMem(d, m); }
void Emitter::Movzx8(Reg d, Reg s) { Rex(false, d, s, s >= 4); B(0x0F); B(0xB6); ModRR(d, s); }
void Emitter::Movzx16(Reg d, Reg s) { Rex(false, d, s); B(0x0F); B(0xB7); ModRR(d, s); }
void Emitter::Movsx(Reg d, Reg s, unsigned from) {
    Rex(true, d, s);
    if (from == 1) { B(0x0F); B(0xBE); }
    else if (from == 2) { B(0x0F); B(0xBF); }
    else B(0x63);
    ModRR(d, s);
}

void Emitter::AluRR(Alu op, Reg d, Reg s, bool w) { Rex(w, s, d); B(static_cast<u8>(static_cast<u8>(op) * 8 + 1)); ModRR(s, d); }
void Emitter::AluRI(Alu op, Reg d, i32 imm, bool w) {
    if (d == RAX && (imm < -128 || imm > 127)) { // accumulator short form (one byte smaller)
        Rex(w, 0, d);
        B(static_cast<u8>(static_cast<u8>(op) * 8 + 5));
        D32(static_cast<u32>(imm));
        return;
    }
    Rex(w, 0, d);
    if (imm >= -128 && imm <= 127) { B(0x83); ModRR(static_cast<u8>(op), d); B(static_cast<u8>(static_cast<i8>(imm))); }
    else { B(0x81); ModRR(static_cast<u8>(op), d); D32(static_cast<u32>(imm)); }
}
void Emitter::AluRM(Alu op, Reg d, Mem m, bool w) { RexM(w, d, m); B(static_cast<u8>(static_cast<u8>(op) * 8 + 3)); ModMem(d, m); }
void Emitter::AluMR(Alu op, Mem m, Reg s, bool w) { RexM(w, s, m); B(static_cast<u8>(static_cast<u8>(op) * 8 + 1)); ModMem(s, m); }
void Emitter::StoreImm8(Mem m, u8 imm) { RexM(false, 0, m); B(0xC6); ModMem(0, m); B(imm); }
void Emitter::AluMI(Alu op, Mem m, i32 imm, bool w) {
    const bool short_form = imm >= -128 && imm <= 127;
    RexM(w, 0, m);
    B(short_form ? 0x83 : 0x81);
    ModMem(static_cast<u8>(op), m);
    if (short_form) B(static_cast<u8>(static_cast<i8>(imm))); else D32(static_cast<u32>(imm));
}
void Emitter::TestI(Reg a, i32 imm, bool w) {
    if (a == RAX) { Rex(w, 0, a); B(0xA9); } else { Rex(w, 0, a); B(0xF7); ModRR(0, a); }
    D32(static_cast<u32>(imm));
}
void Emitter::Bt(Reg bits, Reg index, bool w) { Rex(w, index, bits); B(0x0F); B(0xA3); ModRR(index, bits); }
void Emitter::Test(Reg a, Reg b, bool w) { Rex(w, b, a); B(0x85); ModRR(b, a); }
void Emitter::Not(Reg r, bool w) { Rex(w, 0, r); B(0xF7); ModRR(2, r); }
void Emitter::Neg(Reg r, bool w) { Rex(w, 0, r); B(0xF7); ModRR(3, r); }
void Emitter::ShiftCl(Shift op, Reg r, bool w) { Rex(w, 0, r); B(0xD3); ModRR(static_cast<u8>(op), r); }
void Emitter::ShiftI(Shift op, Reg r, u8 amount, bool w) {
    Rex(w, 0, r);
    if (amount == 1) { B(0xD1); ModRR(static_cast<u8>(op), r); }
    else { B(0xC1); ModRR(static_cast<u8>(op), r); B(amount); }
}
void Emitter::Imul(Reg d, Reg s, bool w) { Rex(w, d, s); B(0x0F); B(0xAF); ModRR(d, s); }
void Emitter::ImulI(Reg d, Reg s, i32 imm, bool w) {
    const bool short_form = imm >= -128 && imm <= 127;
    Rex(w, d, s); B(short_form ? 0x6B : 0x69); ModRR(d, s);
    if (short_form) B(static_cast<u8>(static_cast<i8>(imm))); else D32(static_cast<u32>(imm));
}
void Emitter::Mul(Reg s, bool w) { Rex(w, 0, s); B(0xF7); ModRR(4, s); }
void Emitter::ImulRdx(Reg s, bool w) { Rex(w, 0, s); B(0xF7); ModRR(5, s); }
void Emitter::Bswap(Reg r, bool w) { Rex(w, 0, r); B(0x0F); B(static_cast<u8>(0xC8 | (r & 7))); }
void Emitter::Bsr(Reg d, Reg s, bool w) { Rex(w, d, s); B(0x0F); B(0xBD); ModRR(d, s); }
void Emitter::Setcc(Cond c, Reg d) { Rex(false, 0, d, d >= 4); B(0x0F); B(static_cast<u8>(0x90 | static_cast<u8>(c))); ModRR(0, d); }
void Emitter::SetccM(Cond c, Mem m) { RexM(false, 0, m); B(0x0F); B(static_cast<u8>(0x90 | static_cast<u8>(c))); ModMem(0, m); }
void Emitter::Cmov(Cond c, Reg d, Reg s, bool w) { Rex(w, d, s); B(0x0F); B(static_cast<u8>(0x40 | static_cast<u8>(c))); ModRR(d, s); }
void Emitter::Cqo() { B(0x48); B(0x99); }
void Emitter::Cdq() { B(0x99); }
void Emitter::Div(Reg s, bool w) { Rex(w, 0, s); B(0xF7); ModRR(6, s); }
void Emitter::Idiv(Reg s, bool w) { Rex(w, 0, s); B(0xF7); ModRR(7, s); }

void Emitter::Movups(unsigned d, Mem m) { RexM(false, d, m); B(0x0F); B(0x10); ModMem(d, m); }
void Emitter::MovupsStore(Mem m, unsigned s) { RexM(false, s, m); B(0x0F); B(0x11); ModMem(s, m); }
void Emitter::Vex(VOp o, unsigned r, unsigned x, unsigned b, unsigned n) {
    const u8 low = static_cast<u8>((~n & 15) << 3 | (o.l ? 4 : 0) | o.pp);
    const u8 nr = r & 8 ? 0 : 0x80;
    if (o.map == 1 && !o.w && !(x & 8) && !(b & 8)) { B(0xC5); B(static_cast<u8>(nr | low)); }
    else { B(0xC4); B(static_cast<u8>(nr | (x & 8 ? 0 : 0x40) | (b & 8 ? 0 : 0x20) | o.map)); B(static_cast<u8>((o.w ? 0x80 : 0) | low)); }
    B(o.op);
}
void Emitter::V(VOp o, unsigned d, unsigned n, unsigned m) { Vex(o, d, 0, m, n); ModRR(d, m); }
void Emitter::V(VOp o, unsigned d, unsigned n, Mem m) { Vex(o, d, m.index, m.base, n); ModMem(d, m); }

void Emitter::Rel32To(Label& l) {
    if (l.pos >= 0) { D32(static_cast<u32>(l.pos - static_cast<int>(buf_.size() + 4))); return; }
    l.fixups.push_back(buf_.size());
    D32(0);
}
void Emitter::Jmp(Label& l) { B(0xE9); Rel32To(l); }
void Emitter::Jcc(Cond c, Label& l) { B(0x0F); B(static_cast<u8>(0x80 | static_cast<u8>(c))); Rel32To(l); }
void Emitter::Bind(Label& l) {
    if (l.pos >= 0) { std::fputs("NEXUS JIT internal error: label bound twice\n", stderr); std::abort(); }
    l.pos = static_cast<int>(buf_.size());
    for (size_t f : l.fixups) {
        const u32 rel = static_cast<u32>(l.pos - static_cast<int>(f + 4));
        std::memcpy(&buf_[f], &rel, 4);
    }
    l.fixups.clear();
}
void Emitter::CallR(Reg r) { Rex(false, 0, r); B(0xFF); ModRR(2, r); }
void Emitter::JmpR(Reg r) { Rex(false, 0, r); B(0xFF); ModRR(4, r); }
void Emitter::JmpM(Mem m) { RexM(false, 0, m); B(0xFF); ModMem(4, m); }
void Emitter::CallM(Mem m) { RexM(false, 0, m); B(0xFF); ModMem(2, m); }
void Emitter::Ret() { B(0xC3); }
void Emitter::Push(Reg r) { Rex(false, 0, r); B(static_cast<u8>(0x50 | (r & 7))); }
void Emitter::Pop(Reg r) { Rex(false, 0, r); B(static_cast<u8>(0x58 | (r & 7))); }

} // namespace nexus::jit::x64
