// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS AArch64 encoder (see a64_emit.h).
#include "jit/a64_emit.h"

namespace nexus::jit::a64 {

namespace {
constexpr u32 Sf(bool w) { return w ? 1u << 31 : 0u; }
constexpr u32 Rd(Reg r) { return r; }
constexpr u32 Rn(Reg r) { return u32{r} << 5; }
constexpr u32 Rm(Reg r) { return u32{r} << 16; }
} // namespace

int EncodeBitmask(u64 v, bool w64) {
    if (!w64) v = (v & 0xFFFFFFFFu) | v << 32;
    if (v == 0 || v == ~u64{0}) return -1;
    unsigned size = 64; // the smallest repeating element
    while (size > 2) {
        const unsigned h = size / 2;
        const u64 m = (u64{1} << h) - 1;
        if ((v & m) != ((v >> h) & m)) break;
        size = h;
    }
    const u64 m = size == 64 ? ~u64{0} : (u64{1} << size) - 1, e = v & m;
    // e = ones (a run) rotated right by r within `size` bits
    unsigned ones = 0;
    for (unsigned i = 0; i < size; ++i) ones += (e >> i) & 1;
    const u64 run = (u64{1} << ones) - 1; // ones < size
    for (unsigned r = 0; r < size; ++r) {
        const u64 rot = r ? ((run >> r) | (run << (size - r))) & m : run;
        if (rot != e) continue;
        const unsigned imms = ((~(size * 2 - 1)) & 0x3F) | (ones - 1); // size in the leading bits
        return static_cast<int>((size == 64 ? 1u << 12 : 0u) | r << 6 | imms);
    }
    return -1;
}

void Emitter::MovRI(Reg d, u64 imm) {
    unsigned zero = 0, one = 0; // halfwords that are 0 and 0xFFFF
    for (int i = 0; i < 4; ++i) { const u16 h = static_cast<u16>(imm >> (16 * i)); zero += h == 0; one += h == 0xFFFF; }
    if (zero < 3 && one < 3) {
        if (LogicalImm(Logic::Orr, d, ZR, imm)) return;
        if (!(imm >> 32) && LogicalImm(Logic::Orr, d, ZR, imm, false)) return;
        if (!(imm >> 32) && (imm >> 16) != 0 && (imm & 0xFFFF) == 0xFFFF) { I(0x12800000u | u32(~(imm >> 16) & 0xFFFF) << 5 | 1u << 21 | Rd(d)); return; } // movn w, lsl 16
    }
    const bool inverted = one > zero;
    const u16 fill = inverted ? 0xFFFF : 0;
    bool first = true;
    for (u32 i = 0; i < 4; ++i) {
        const u16 h = static_cast<u16>(imm >> (16 * i));
        if (h == fill && !(first && i == 3)) continue;
        if (first) I((inverted ? 0x92800000u : 0xD2800000u) | i << 21 | u32{static_cast<u16>(inverted ? ~h : h)} << 5 | Rd(d));
        else I(0xF2800000u | i << 21 | u32{h} << 5 | Rd(d));
        first = false;
    }
}
void Emitter::AddSub(bool sub, bool flags, Reg d, Reg n, Reg m, bool w, Shift sh, unsigned amount) {
    I(0x0B000000u | Sf(w) | u32{sub} << 30 | u32{flags} << 29 | static_cast<u32>(sh) << 22 | Rm(m) | amount << 10 | Rn(n) | Rd(d));
}
void Emitter::AddSubImm(bool sub, bool flags, Reg d, Reg n, u32 imm, bool w) {
    const bool high = imm >= 0x1000;
    I(0x11000000u | Sf(w) | u32{sub} << 30 | u32{flags} << 29 | u32{high} << 22 | (high ? imm >> 12 : imm) << 10 | Rn(n) | Rd(d));
}
void Emitter::AdcSbc(bool sub, bool flags, Reg d, Reg n, Reg m, bool w) { I(0x1A000000u | Sf(w) | u32{sub} << 30 | u32{flags} << 29 | Rm(m) | Rn(n) | Rd(d)); }
void Emitter::Logical(Logic op, Reg d, Reg n, Reg m, bool w, bool invert, Shift sh, unsigned amount) {
    I(0x0A000000u | Sf(w) | static_cast<u32>(op) << 29 | static_cast<u32>(sh) << 22 | u32{invert} << 21 | Rm(m) | amount << 10 | Rn(n) | Rd(d));
}
bool Emitter::LogicalImm(Logic op, Reg d, Reg n, u64 imm, bool w) {
    const int b = EncodeBitmask(imm, w);
    if (b < 0) return false;
    I(0x12000000u | Sf(w) | static_cast<u32>(op) << 29 | static_cast<u32>(b) << 10 | Rn(n) | Rd(d));
    return true;
}
void Emitter::ShiftV(Shift op, Reg d, Reg n, Reg m, bool w) { I(0x1AC02000u | Sf(w) | static_cast<u32>(op) << 10 | Rm(m) | Rn(n) | Rd(d)); }
void Emitter::ShiftI(Shift op, Reg d, Reg n, unsigned amount, bool w) {
    const unsigned bits = w ? 64 : 32;
    const u32 sfn = w ? 1u << 31 | 1u << 22 : 0u;
    switch (op) {
    case Shift::Lsl: I(0x53000000u | sfn | ((bits - amount) & (bits - 1)) << 16 | (bits - 1 - amount) << 10 | Rn(n) | Rd(d)); break;
    case Shift::Lsr: I(0x53000000u | sfn | amount << 16 | (bits - 1) << 10 | Rn(n) | Rd(d)); break;
    case Shift::Asr: I(0x13000000u | sfn | amount << 16 | (bits - 1) << 10 | Rn(n) | Rd(d)); break;
    case Shift::Ror: I(0x13800000u | sfn | Rm(n) | amount << 10 | Rn(n) | Rd(d)); break; // EXTR
    }
}
void Emitter::Ubfx(Reg d, Reg n, unsigned lsb, unsigned width, bool w) { I(0x53000000u | (w ? 1u << 31 | 1u << 22 : 0u) | lsb << 16 | (lsb + width - 1) << 10 | Rn(n) | Rd(d)); }
void Emitter::Sbfx(Reg d, Reg n, unsigned lsb, unsigned width, bool w) { I(0x13000000u | (w ? 1u << 31 | 1u << 22 : 0u) | lsb << 16 | (lsb + width - 1) << 10 | Rn(n) | Rd(d)); }
void Emitter::Mul(Reg d, Reg n, Reg m, bool w) { I(0x1B007C00u | Sf(w) | Rm(m) | Rn(n) | Rd(d)); }
void Emitter::Mulh(bool is_signed, Reg d, Reg n, Reg m) { I((is_signed ? 0x9B407C00u : 0x9BC07C00u) | Rm(m) | Rn(n) | Rd(d)); }
void Emitter::Div(bool is_signed, Reg d, Reg n, Reg m, bool w) { I(0x1AC00800u | Sf(w) | u32{is_signed} << 10 | Rm(m) | Rn(n) | Rd(d)); }
void Emitter::Csel(Reg d, Reg n, Reg m, Cond c, bool w) { I(0x1A800000u | Sf(w) | Rm(m) | static_cast<u32>(c) << 12 | Rn(n) | Rd(d)); }
void Emitter::ReadNzcv(Reg d) { I(0xD53B4200u | Rd(d)); }
void Emitter::WriteNzcv(Reg s) { I(0xD51B4200u | Rd(s)); }

void Emitter::Load(Reg t, Reg base, u32 off, unsigned log2) { I(0x39400000u | log2 << 30 | (off >> log2) << 10 | Rn(base) | Rd(t)); }
void Emitter::Store(Reg t, Reg base, u32 off, unsigned log2) { I(0x39000000u | log2 << 30 | (off >> log2) << 10 | Rn(base) | Rd(t)); }
void Emitter::LoadR(Reg t, Reg base, Reg index, unsigned log2) { I(0x38606800u | log2 << 30 | Rm(index) | Rn(base) | Rd(t)); }
void Emitter::StoreR(Reg t, Reg base, Reg index, unsigned log2) { I(0x38206800u | log2 << 30 | Rm(index) | Rn(base) | Rd(t)); }
namespace {
constexpr u32 Pair(u32 op, Reg t, Reg t2, Reg base, i32 off) { return op | (static_cast<u32>(off / 8) & 0x7F) << 15 | u32{t2} << 10 | Rn(base) | Rd(t); }
} // namespace
void Emitter::Ldp(Reg t, Reg t2, Reg base, i32 off) { I(Pair(0xA9400000u, t, t2, base, off)); }
void Emitter::Stp(Reg t, Reg t2, Reg base, i32 off) { I(Pair(0xA9000000u, t, t2, base, off)); }
void Emitter::StpPre(Reg t, Reg t2, Reg base, i32 off) { I(Pair(0xA9800000u, t, t2, base, off)); }
void Emitter::LdpPost(Reg t, Reg t2, Reg base, i32 off) { I(Pair(0xA8C00000u, t, t2, base, off)); }

void Emitter::Fix(u32 at, int target) {
    const i32 d = target - static_cast<i32>(at);
    u32& w = buf_[at];
    if ((w & 0x7C000000u) == 0x14000000u) { // B
        if (d < -(1 << 25) || d >= 1 << 25) ok_ = false;
        w |= static_cast<u32>(d) & 0x3FFFFFFu;
    } else { // B.cond, CBZ, CBNZ
        if (d < -(1 << 18) || d >= 1 << 18) ok_ = false;
        w |= (static_cast<u32>(d) & 0x7FFFFu) << 5;
    }
}
void Emitter::Branch(u32 op, Label& l) {
    const u32 at = static_cast<u32>(buf_.size());
    I(op);
    if (l.pos >= 0) Fix(at, l.pos); else l.fixups.push_back(at);
}
void Emitter::B(Label& l) { Branch(0x14000000u, l); }
void Emitter::Bcond(Cond c, Label& l) { Branch(0x54000000u | static_cast<u32>(c), l); }
void Emitter::Cbz(bool nonzero, Reg r, Label& l, bool w) { Branch(0x34000000u | Sf(w) | u32{nonzero} << 24 | Rd(r), l); }
void Emitter::Bind(Label& l) {
    l.pos = static_cast<int>(buf_.size());
    for (u32 at : l.fixups) Fix(at, l.pos);
    l.fixups.clear();
}

} // namespace nexus::jit::a64
