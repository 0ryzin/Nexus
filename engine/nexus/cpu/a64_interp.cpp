// SPDX-License-Identifier: GPL-3.0-or-later
#include "cpu/a64_interp.h"

#include <atomic>
#include <cstring>

#include <bit>

namespace nexus::cpu {
namespace {

constexpr u64 Mask(bool sf) { return sf ? ~0ull : 0xFFFFFFFFull; }
constexpr u64 Sign(bool sf) { return sf ? 1ull << 63 : 1ull << 31; }
constexpr i64 SExt(u64 v, unsigned bits) {
    const u64 m = 1ull << (bits - 1);
    return static_cast<i64>(((v & ((bits == 64) ? ~0ull : ((1ull << bits) - 1))) ^ m) - m);
}

struct Flags {
    bool n, z, c, v;
};

// AddWithCarry(x, y, carry_in) from the Arm ARM, for a 32- or 64-bit operation.
u64 AddWithCarry(u64 x, u64 y, bool carry_in, bool sf, Flags& f) {
    const unsigned bits = sf ? 64 : 32;
    x &= Mask(sf);
    y &= Mask(sf);
    const unsigned __int128 usum = static_cast<unsigned __int128>(x) + y + (carry_in ? 1 : 0);
    const u64 result = static_cast<u64>(usum) & Mask(sf);
    const __int128 ssum = static_cast<__int128>(SExt(x, bits)) + static_cast<__int128>(SExt(y, bits)) + (carry_in ? 1 : 0);
    f.n = (result & Sign(sf)) != 0;
    f.z = result == 0;
    f.c = (usum >> bits) != 0;
    f.v = ssum != static_cast<__int128>(SExt(result, bits));
    return result;
}

u64 ShiftValue(u64 v, unsigned type, unsigned amount, bool sf) {
    const unsigned bits = sf ? 64 : 32;
    v &= Mask(sf);
    amount %= bits;
    switch (type) {
    case 0: return (v << amount) & Mask(sf);
    case 1: return v >> amount;
    case 2: return static_cast<u64>(SExt(v, bits) >> amount) & Mask(sf);
    default: return amount == 0 ? v : (((v >> amount) | (v << (bits - amount))) & Mask(sf));
    }
}

u64 ExtendValue(u64 v, unsigned option, unsigned shift, bool sf) {
    switch (option) {
    case 0: v &= 0xFF; break;
    case 1: v &= 0xFFFF; break;
    case 2: v &= 0xFFFFFFFFull; break;
    case 3: break;
    case 4: v = static_cast<u64>(SExt(v, 8)); break;
    case 5: v = static_cast<u64>(SExt(v, 16)); break;
    case 6: v = static_cast<u64>(SExt(v, 32)); break;
    default: break;
    }
    return (v << shift) & Mask(sf);
}

constexpr u32 SysReg(u32 op0, u32 op1, u32 crn, u32 crm, u32 op2) {
    return (op0 << 14) | (op1 << 11) | (crn << 7) | (crm << 3) | op2;
}
constexpr u32 kTpidrEl0 = SysReg(3, 3, 13, 0, 2);
constexpr u32 kTpidrroEl0 = SysReg(3, 3, 13, 0, 3);
constexpr u32 kCntfrqEl0 = SysReg(3, 3, 14, 0, 0);
constexpr u32 kCntpctEl0 = SysReg(3, 3, 14, 0, 1); // (what the console's own libraries read; no offset between the two)
constexpr u32 kCntvctEl0 = SysReg(3, 3, 14, 0, 2);
constexpr u32 kCtrEl0 = SysReg(3, 3, 0, 0, 1);
constexpr u32 kDczidEl0 = SysReg(3, 3, 0, 0, 7);
constexpr u32 kNzcv = SysReg(3, 3, 4, 2, 0);
constexpr u32 kFpcr = SysReg(3, 3, 4, 4, 0);
constexpr u32 kFpsr = SysReg(3, 3, 4, 4, 1);

} // namespace

bool Interpreter::CondHolds(unsigned cond) const {
    bool r = false;
    switch (cond >> 1) {
    case 0: r = s_.z; break;
    case 1: r = s_.c; break;
    case 2: r = s_.n; break;
    case 3: r = s_.v; break;
    case 4: r = s_.c && !s_.z; break;
    case 5: r = s_.n == s_.v; break;
    case 6: r = s_.n == s_.v && !s_.z; break;
    default: r = true; break;
    }
    return (cond & 1) && cond != 15 ? !r : r;
}

HaltInfo Interpreter::Fault(const Inst& i, MemFault f, u64 addr, Access a) {
    HaltInfo h;
    h.reason = Halt::MemoryFault;
    h.word = i.raw;
    h.addr = addr;
    h.fault = f;
    h.access = a;
    h.what = i.name;
    return h;
}

HaltInfo Interpreter::Step() {
    u32 word = 0;
    if (const auto f = mem_.ReadValue(s_.pc, word, Access::Execute); f != MemFault::None) {
        HaltInfo h;
        h.reason = Halt::MemoryFault;
        h.addr = s_.pc;
        h.fault = f;
        h.access = Access::Execute;
        h.what = "instruction fetch";
        return h;
    }
    const Inst i = Decode(word);
    HaltInfo h = Exec(i);
    if (h.reason == Halt::None || h.reason == Halt::Svc) ++count_;
    return h;
}

HaltInfo Interpreter::ExecuteDecoded(const Inst& i) {
    HaltInfo h = Exec(i);
    if (h.reason == Halt::None || h.reason == Halt::Svc) ++count_;
    return h;
}

HaltInfo Interpreter::Run(u64 max_steps) {
    for (u64 n = 0; n < max_steps; ++n) {
        HaltInfo h = Step();
        if (h.reason != Halt::None) return h;
    }
    HaltInfo h;
    h.reason = Halt::StepLimit;
    return h;
}

HaltInfo Interpreter::Exec(const Inst& i) {
    HaltInfo none;
    u64 next = s_.pc + 4;
    const bool sf = i.sf;
    auto done = [&] { s_.pc = next; return none; };
    auto halt = [&](Halt r, const char* what) {
        HaltInfo h;
        h.reason = r;
        h.word = i.raw;
        h.what = what;
        return h;
    };

    if (i.a78c && !features.a78c) return halt(Halt::Undefined, "an instruction of the Switch 2's processor");
    switch (i.op) {
    case Op::Undefined: return halt(Halt::Undefined, i.name);
    case Op::Unsupported: return halt(Halt::Unsupported, i.name);
    case Op::Simd: return ExecSimd(i);
    case Op::VecLdSt: return ExecVecLdSt(i);

    case Op::PcRel: {
        const u64 base = i.opc ? (s_.pc & ~0xFFFull) : s_.pc;
        WriteX(i.rd, base + static_cast<u64>(i.imm), true);
        return done();
    }
    case Op::AddSubImm: {
        Flags f;
        const u64 a = ReadSP(i.rn);
        const u64 r = i.sub ? AddWithCarry(a, ~static_cast<u64>(i.imm), true, sf, f)
                            : AddWithCarry(a, static_cast<u64>(i.imm), false, sf, f);
        if (i.set_flags) {
            s_.n = f.n; s_.z = f.z; s_.c = f.c; s_.v = f.v;
            WriteX(i.rd, r, sf);
        } else {
            WriteSP(i.rd, r, sf);
        }
        return done();
    }
    case Op::LogicalImm: {
        const u64 a = ReadX(i.rn) & Mask(sf);
        u64 r = 0;
        switch (i.opc) {
        case 0: case 3: r = a & i.wmask; break;
        case 1: r = a | i.wmask; break;
        default: r = a ^ i.wmask; break;
        }
        if (i.opc == 3) {
            s_.n = (r & Sign(sf)) != 0; s_.z = r == 0; s_.c = false; s_.v = false;
            WriteX(i.rd, r, sf);
        } else {
            WriteSP(i.rd, r, sf);
        }
        return done();
    }
    case Op::MoveWide: {
        const u64 imm = static_cast<u64>(i.imm) << i.amount;
        if (i.opc == 0) WriteX(i.rd, ~imm, sf);
        else if (i.opc == 2) WriteX(i.rd, imm, sf);
        else WriteX(i.rd, (ReadX(i.rd) & ~(0xFFFFull << i.amount)) | imm, sf);
        return done();
    }
    case Op::Bitfield: {
        const unsigned bits = sf ? 64 : 32;
        const u64 src = ReadX(i.rn) & Mask(sf);
        const u64 dst = i.opc == 1 ? ReadX(i.rd) & Mask(sf) : 0;
        const u64 bot = (i.opc == 1 ? (dst & ~i.wmask) : 0) | (ShiftValue(src, 3, i.amount, sf) & i.wmask);
        u64 r;
        if (i.opc == 0) { // SBFM
            const u64 top = ((src >> i.imms) & 1) ? Mask(sf) : 0;
            r = (top & ~i.tmask) | (bot & i.tmask);
        } else if (i.opc == 1) { // BFM
            r = (dst & ~i.tmask) | (bot & i.tmask);
        } else { // UBFM
            r = bot & i.tmask;
        }
        (void)bits;
        WriteX(i.rd, r, sf);
        return done();
    }
    case Op::Extract: {
        const unsigned bits = sf ? 64 : 32;
        const u64 hi = ReadX(i.rn) & Mask(sf), lo = ReadX(i.rm) & Mask(sf);
        const u64 r = i.imms == 0 ? lo : (((lo >> i.imms) | (hi << (bits - i.imms))) & Mask(sf));
        WriteX(i.rd, r, sf);
        return done();
    }
    case Op::LogicalShift: {
        const u64 a = ReadX(i.rn) & Mask(sf);
        u64 b = ShiftValue(ReadX(i.rm), i.shift, i.amount, sf);
        if (i.n) b = ~b & Mask(sf);
        u64 r;
        switch (i.opc) {
        case 0: case 3: r = a & b; break;
        case 1: r = a | b; break;
        default: r = a ^ b; break;
        }
        if (i.opc == 3) { s_.n = (r & Sign(sf)) != 0; s_.z = r == 0; s_.c = false; s_.v = false; }
        WriteX(i.rd, r, sf);
        return done();
    }
    case Op::AddSubShift: {
        Flags f;
        const u64 a = ReadX(i.rn);
        const u64 b = ShiftValue(ReadX(i.rm), i.shift, i.amount, sf);
        const u64 r = i.sub ? AddWithCarry(a, ~b, true, sf, f) : AddWithCarry(a, b, false, sf, f);
        if (i.set_flags) { s_.n = f.n; s_.z = f.z; s_.c = f.c; s_.v = f.v; }
        WriteX(i.rd, r, sf);
        return done();
    }
    case Op::AddSubExt: {
        Flags f;
        const u64 a = ReadSP(i.rn);
        const u64 b = ExtendValue(ReadX(i.rm), i.shift, i.amount, sf);
        const u64 r = i.sub ? AddWithCarry(a, ~b, true, sf, f) : AddWithCarry(a, b, false, sf, f);
        if (i.set_flags) {
            s_.n = f.n; s_.z = f.z; s_.c = f.c; s_.v = f.v;
            WriteX(i.rd, r, sf);
        } else {
            WriteSP(i.rd, r, sf);
        }
        return done();
    }
    case Op::AddSubCarry: {
        Flags f;
        const u64 a = ReadX(i.rn);
        u64 b = ReadX(i.rm);
        if (i.sub) b = ~b;
        const u64 r = AddWithCarry(a, b, s_.c, sf, f);
        if (i.set_flags) { s_.n = f.n; s_.z = f.z; s_.c = f.c; s_.v = f.v; }
        WriteX(i.rd, r, sf);
        return done();
    }
    case Op::CondCompare: {
        if (CondHolds(i.cond)) {
            Flags f;
            const u64 a = ReadX(i.rn);
            const u64 b = i.n ? i.rm : ReadX(i.rm); // rm holds imm5 in the immediate form
            if (i.sub) AddWithCarry(a, ~b, true, sf, f); else AddWithCarry(a, b, false, sf, f);
            s_.n = f.n; s_.z = f.z; s_.c = f.c; s_.v = f.v;
        } else {
            s_.n = i.opc & 8; s_.z = i.opc & 4; s_.c = i.opc & 2; s_.v = i.opc & 1;
        }
        return done();
    }
    case Op::CondSelect: {
        u64 r;
        if (CondHolds(i.cond)) {
            r = ReadX(i.rn);
        } else {
            r = ReadX(i.rm);
            if (i.opc == 1) r += 1;
            else if (i.opc == 2) r = ~r;
            else if (i.opc == 3) r = ~r + 1;
        }
        WriteX(i.rd, r, sf);
        return done();
    }
    case Op::DataProc1: {
        const unsigned bits = sf ? 64 : 32;
        const u64 v = ReadX(i.rn) & Mask(sf);
        u64 r = 0;
        switch (i.opc) {
        case 0: // RBIT
            for (unsigned b = 0; b < bits; ++b) r |= ((v >> b) & 1) << (bits - 1 - b);
            break;
        case 1: // REV16: swap the bytes of each halfword
            for (unsigned h = 0; h < bits; h += 16) r |= (((v >> h) & 0xFF) << (h + 8)) | (((v >> (h + 8)) & 0xFF) << h);
            break;
        case 2: // REV (32-bit) / REV32 (64-bit: each word)
            for (unsigned w = 0; w < bits; w += 32) r |= static_cast<u64>(__builtin_bswap32(static_cast<u32>(v >> w))) << w;
            break;
        case 3: r = __builtin_bswap64(v); break; // REV (64-bit)
        case 4: // CLZ
            r = sf ? static_cast<u64>(std::countl_zero(v)) : static_cast<u64>(std::countl_zero(static_cast<u32>(v)));
            break;
        default: { // CLS: leading bits equal to the sign bit, not counting the sign bit itself
            const u64 x = (v ^ (sf ? static_cast<u64>(SExt(v, 64) >> 1) : (static_cast<u64>(SExt(v, 32) >> 1) & 0xFFFFFFFFull))) & Mask(sf);
            r = (sf ? static_cast<u64>(std::countl_zero(x)) : static_cast<u64>(std::countl_zero(static_cast<u32>(x)))) - 1;
            break;
        }
        }
        WriteX(i.rd, r, sf);
        return done();
    }
    case Op::DataProc2:
        if (i.opc >= 16) { // CRC32 / CRC32C: bitwise reflected CRC, no inversion of the accumulator
            const unsigned bytes = 1u << (i.opc & 3);
            const u32 poly = (i.opc & 4) ? 0x82F63B78u : 0xEDB88320u;
            u32 acc = static_cast<u32>(ReadX(i.rn));
            u64 data = ReadX(i.rm);
            for (unsigned k = 0; k < bytes; ++k) {
                acc ^= static_cast<u32>(data & 0xFF);
                data >>= 8;
                for (int b = 0; b < 8; ++b) acc = (acc >> 1) ^ ((acc & 1) ? poly : 0);
            }
            WriteX(i.rd, acc, false);
            return done();
        }
        {
        const u64 a = ReadX(i.rn) & Mask(sf), b = ReadX(i.rm) & Mask(sf);
        const unsigned bits = sf ? 64 : 32;
        u64 r = 0;
        switch (i.opc) {
        case 2: r = b == 0 ? 0 : a / b; break;
        case 3: {
            if (b == 0) { r = 0; break; }
            const i64 sa = SExt(a, bits), sb = SExt(b, bits);
            const i64 min = sf ? INT64_MIN : static_cast<i64>(INT32_MIN);
            r = (sa == min && sb == -1) ? static_cast<u64>(min) : static_cast<u64>(sa / sb);
            break;
        }
        default: r = ShiftValue(a, i.opc - 8, static_cast<unsigned>(b % bits), sf); break;
        }
        WriteX(i.rd, r, sf);
        return done();
    }
    case Op::DataProc3: {
        const u64 a = ReadX(i.rn), b = ReadX(i.rm), acc = ReadX(i.ra);
        u64 r = 0;
        switch (i.opc) {
        case 0: r = i.sub ? acc - a * b : acc + a * b; break;
        case 1: {
            const u64 p = static_cast<u64>(SExt(a, 32) * SExt(b, 32));
            r = i.sub ? acc - p : acc + p;
            break;
        }
        case 2: r = static_cast<u64>((static_cast<__int128>(static_cast<i64>(a)) * static_cast<i64>(b)) >> 64); break;
        case 5: {
            const u64 p = (a & 0xFFFFFFFFull) * (b & 0xFFFFFFFFull);
            r = i.sub ? acc - p : acc + p;
            break;
        }
        default: r = static_cast<u64>((static_cast<unsigned __int128>(a) * b) >> 64); break;
        }
        WriteX(i.rd, r, sf);
        return done();
    }

    case Op::Branch:
        if (i.opc) WriteX(30, s_.pc + 4, true);
        next = s_.pc + static_cast<u64>(i.imm);
        return done();
    case Op::BranchCond:
        if (CondHolds(i.cond)) next = s_.pc + static_cast<u64>(i.imm);
        return done();
    case Op::CompareBranch: {
        const u64 v = ReadX(i.rd) & Mask(sf);
        if ((v == 0) != (i.opc == 1)) next = s_.pc + static_cast<u64>(i.imm);
        return done();
    }
    case Op::TestBranch: {
        const bool bit = (ReadX(i.rd) >> i.amount) & 1;
        if (bit == (i.opc == 1)) next = s_.pc + static_cast<u64>(i.imm);
        return done();
    }
    case Op::PointerAuth: {
        // A pointer is never signed: PAC* leave it as it is, AUT* find it so, and every check holds. Programs sign and check with keys
        // they cannot see, so they cannot tell, but for a signature made to be compared (PACGA), which is one of the same operands always.
        if (i.opc == 64) { // PACGA: 32 bits in the upper half
            u64 h = ReadX(i.rn) ^ 0x9E3779B97F4A7C15ull;
            h = (h ^ h >> 30) * 0xBF58476D1CE4E5B9ull;
            h ^= ReadSP(i.rm);
            h = (h ^ h >> 27) * 0x94D049BB133111EBull;
            WriteX(i.rd, (h ^ h >> 31) & 0xFFFFFFFF00000000ull, true);
        } else if (i.opc >= 16) { // XPACI, XPACD: the bits of a signature become copies of bit 55
            const u64 v = ReadX(i.rd), bits = i.opc == 16 ? 0xFFFF000000000000ull : 0x007F000000000000ull; // (data pointers keep their tag)
            WriteX(i.rd, v >> 55 & 1 ? v | bits : v & ~bits, true);
        }
        return done();
    }
    case Op::FlagOp:
        switch (i.opc) {
        case 0: { // RMIF: bits of a rotated register into the flags of a mask
            const u32 r = i.raw >> 15 & 63, mask = i.raw & 15;
            const u64 x = ReadX(i.rn), v = r ? x >> r | x << (64 - r) : x;
            if (mask & 8) s_.n = v >> 3 & 1;
            if (mask & 4) s_.z = v >> 2 & 1;
            if (mask & 2) s_.c = v >> 1 & 1;
            if (mask & 1) s_.v = v & 1;
            break;
        }
        case 1: case 2: { // SETF8, SETF16
            const u32 top = i.opc == 1 ? 7 : 15;
            const u64 x = ReadX(i.rn);
            s_.n = x >> top & 1;
            s_.z = !(x & ((u64{2} << top) - 1));
            s_.v = (x >> top & 1) != (x >> (top + 1) & 1);
            break;
        }
        case 3: s_.c = !s_.c; break; // CFINV
        case 4: { // XAFLAG
            const bool n = !s_.c && !s_.z, z = s_.z && s_.c, c = s_.c || s_.z, v = !s_.c && s_.z;
            s_.n = n; s_.z = z; s_.c = c; s_.v = v;
            break;
        }
        default: { // AXFLAG
            const bool z = s_.z || s_.v, c = s_.c && !s_.v;
            s_.n = false; s_.z = z; s_.c = c; s_.v = false;
            break;
        }
        }
        return done();
    case Op::BranchReg: {
        const u64 target = ReadX(i.rn);
        if (i.opc == 1) WriteX(30, s_.pc + 4, true);
        next = target;
        return done();
    }
    case Op::Svc: {
        s_.pc = next;
        HaltInfo h;
        h.reason = Halt::Svc;
        h.word = i.raw;
        h.imm = static_cast<u32>(i.imm);
        h.what = "svc";
        return h;
    }
    case Op::Brk: {
        HaltInfo h = halt(Halt::Brk, "brk");
        h.imm = static_cast<u32>(i.imm);
        return h;
    }
    case Op::Hint:
    case Op::Barrier: HostFence(); return done();
    case Op::ClearExcl: s_.excl_valid = false; return done();
    case Op::Sys: { // imm = op1:CRn:CRm:op2
        const u32 key = static_cast<u32>(i.imm);
        const u64 addr = ReadX(i.rd);
        constexpr u32 K = 3u << 11 | 7u << 7; // op1 = 3, CRn = 7
        if (key == (K | 4u << 3 | 1)) { // DC ZVA: zero the 64-byte block containing the address
            const u64 base = addr & ~u64{63};
            u8 zeros[64] = {};
            if (const auto f = mem_.Write(base, zeros, 64); f != MemFault::None) return Fault(i, f, base, Access::Write);
            return done();
        }
        if (key == (K | 10u << 3 | 1) || key == (K | 11u << 3 | 1) || key == (K | 14u << 3 | 1) || (features.a78c && (key == (K | 12u << 3 | 1) || key == (K | 13u << 3 | 1)))) return done(); // DC CVAC / CVAU / CIVAC, CVAP / CVADP
        if (key == (K | 5u << 3 | 1)) { // IC IVAU
            if (on_icache_invalidate) on_icache_invalidate(addr);
            return done();
        }
        return halt(Halt::Unsupported, "SYS (operation needs EL1)");
    }
    case Op::Mrs: {
        u64 v;
        switch (static_cast<u32>(i.imm)) {
        case kTpidrEl0: v = s_.tpidr_el0; break;
        case kTpidrroEl0: v = s_.tpidrro_el0; break;
        case kCntfrqEl0: v = s_.cntfrq_el0; break;
        case kCntpctEl0: case kCntvctEl0: v = read_counter ? read_counter() : s_.cntvct_el0; break;
        case kNzcv: v = (static_cast<u64>(s_.n) << 31) | (static_cast<u64>(s_.z) << 30) | (static_cast<u64>(s_.c) << 29) | (static_cast<u64>(s_.v) << 28); break;
        case kFpcr: v = s_.fpcr; break;
        case kFpsr: v = s_.fpsr; break;
        case kCtrEl0: v = s_.ctr_el0; break;
        case kDczidEl0: v = s_.dczid_el0; break;
        default: return halt(Halt::Unsupported, "mrs (system register not implemented)");
        }
        WriteX(i.rd, v, true);
        return done();
    }
    case Op::Msr: {
        const u64 v = ReadX(i.rd);
        switch (static_cast<u32>(i.imm)) {
        case kTpidrEl0: s_.tpidr_el0 = v; break;
        case kNzcv: s_.n = v >> 31 & 1; s_.z = v >> 30 & 1; s_.c = v >> 29 & 1; s_.v = v >> 28 & 1; break;
        case kFpcr: s_.fpcr = static_cast<u32>(v) & kFpcrMask; break;
        case kFpsr: s_.fpsr = static_cast<u32>(v) & kFpsrMask; break;
        default: return halt(Halt::Unsupported, "msr (system register not implemented or read-only at EL0)");
        }
        return done();
    }

    case Op::FpData1: case Op::FpCompare: case Op::FpImm: case Op::FpCondCmp:
    case Op::FpData2: case Op::FpCondSel: case Op::FpData3: case Op::FpConv: return ExecFp(i);

    case Op::LoadLiteral:
    case Op::LoadStorePair:
    case Op::LoadStoreImm:
        if (i.ordered) std::atomic_thread_fence(std::memory_order_seq_cst);
        [[fallthrough]];
    case Op::LoadStoreReg:
    case Op::LoadStoreExcl: case Op::Atomic: case Op::CompareSwap: return ExecLoadStore(i);
    }
    return halt(Halt::Unsupported, "unhandled op");
}

HaltInfo Interpreter::ExecLoadStore(const Inst& i) {
    HaltInfo none;
    auto commit = [&] { s_.pc += 4; return none; };
    auto load = [&](u64 addr, unsigned bytes, u64& out, HaltInfo& err) {
        out = 0;
        if (const auto f = mem_.Read(addr, &out, bytes); f != MemFault::None) { err = Fault(i, f, addr, Access::Read); return false; }
        return true;
    };
    auto store = [&](u64 addr, unsigned bytes, u64 v, HaltInfo& err) {
        if (const auto f = mem_.Write(addr, &v, bytes); f != MemFault::None) { err = Fault(i, f, addr, Access::Write); return false; }
        return true;
    };
    HaltInfo err;

    if (i.vec) { // SIMD&FP register transfers (little-endian host assumed)
        const unsigned bytes = 1u << i.size;
        u8 buf[2][16] = {};
        auto vload = [&](u64 addr, u8* out) {
            if (const auto f = mem_.Read(addr, out, bytes); f != MemFault::None) { err = Fault(i, f, addr, Access::Read); return false; }
            return true;
        };
        auto vstore = [&](u64 addr, const u8* in) {
            if (const auto f = mem_.Write(addr, in, bytes); f != MemFault::None) { err = Fault(i, f, addr, Access::Write); return false; }
            return true;
        };
        if (i.op == Op::LoadLiteral) {
            if (!vload(s_.pc + static_cast<u64>(i.imm), buf[0])) return err;
            WriteVBytes(i.rd, buf[0], bytes);
            return commit();
        }
        if (i.op == Op::LoadStorePair) {
            const u64 base = ReadSP(i.rn);
            const u64 addr = i.index == Index::PostIndex ? base : base + static_cast<u64>(i.imm);
            if (i.load) {
                if (!vload(addr, buf[0]) || !vload(addr + bytes, buf[1])) return err;
                WriteVBytes(i.rd, buf[0], bytes);
                WriteVBytes(i.rt2, buf[1], bytes);
            } else {
                ReadVBytes(i.rd, bytes, buf[0]);
                ReadVBytes(i.rt2, bytes, buf[1]);
                if (!vstore(addr, buf[0]) || !vstore(addr + bytes, buf[1])) return err;
            }
            if (i.index != Index::Offset) WriteSP(i.rn, base + static_cast<u64>(i.imm), true);
            return commit();
        }
        const u64 base = ReadSP(i.rn);
        u64 addr;
        if (i.op == Op::LoadStoreReg) addr = base + ExtendValue(ReadX(i.rm), i.shift == 3 ? 3 : i.shift, i.amount, true);
        else addr = i.index == Index::PostIndex ? base : base + static_cast<u64>(i.imm);
        if (i.load) {
            if (!vload(addr, buf[0])) return err;
            WriteVBytes(i.rd, buf[0], bytes);
        } else {
            ReadVBytes(i.rd, bytes, buf[0]);
            if (!vstore(addr, buf[0])) return err;
        }
        if (i.op == Op::LoadStoreImm && i.index != Index::Offset) WriteSP(i.rn, base + static_cast<u64>(i.imm), true);
        return commit();
    }

    if (i.op == Op::LoadLiteral) {
        const u64 addr = s_.pc + static_cast<u64>(i.imm);
        if (i.opc == 3) return commit(); // PRFM (literal)
        const unsigned bytes = i.opc == 0 ? 4 : (i.opc == 1 ? 8 : 4);
        u64 v;
        if (!load(addr, bytes, v, err)) return err;
        if (i.opc == 2) { WriteX(i.rd, static_cast<u64>(SExt(v, 32)), true); }
        else WriteX(i.rd, v, i.opc == 1);
        return commit();
    }

    if (i.op == Op::Atomic) { // one step for all others: tried again when another core was faster
        const unsigned bytes = 1u << i.size;
        const u64 addr = ReadSP(i.rn), operand = ReadX(i.rm), mask = bytes == 8 ? ~u64{0} : (u64{1} << 8 * bytes) - 1;
        for (;;) {
            u64 old;
            if (!load(addr, bytes, old, err)) return err;
            const auto sign = [&](u64 x) { return SExt(x, 8 * bytes); };
            u64 v = 0;
            switch (i.opc) {
            case 0: v = old + operand; break;
            case 1: v = old & ~operand; break;
            case 2: v = old ^ operand; break;
            case 3: v = old | operand; break;
            case 4: v = sign(old) > sign(operand) ? old : operand; break;
            case 5: v = sign(old) < sign(operand) ? old : operand; break;
            case 6: v = (old & mask) > (operand & mask) ? old : operand; break;
            case 7: v = (old & mask) < (operand & mask) ? old : operand; break;
            default: v = operand; break; // SWP
            }
            v &= mask;
            bool ok = false;
            const u64 expected[2] = {old, 0};
            if (const auto f = mem_.CompareExchange(addr, expected, &v, bytes, ok); f != MemFault::None) return Fault(i, f, addr, Access::Write);
            if (!ok) continue;
            if (i.rd != 31) WriteX(i.rd, old, i.size == 3);
            return commit();
        }
    }
    if (i.op == Op::CompareSwap) { // Rs (and its neighbour): what is expected, then what was there; Rt: the new value
        const unsigned eb = 1u << i.size, bytes = i.sub ? 2 * eb : eb;
        const u64 addr = ReadSP(i.rn);
        u8 want[16] = {}, with[16] = {}, found[16] = {};
        for (unsigned k = 0; k <= unsigned{i.sub}; ++k) {
            const u64 e = ReadX(static_cast<u8>(i.rm + k)), n = ReadX(static_cast<u8>(i.rd + k));
            std::memcpy(want + k * eb, &e, eb);
            std::memcpy(with + k * eb, &n, eb);
        }
        for (;;) {
            bool ok = false;
            if (const auto f = mem_.CompareExchange(addr, want, with, bytes, ok); f != MemFault::None) return Fault(i, f, addr, Access::Write);
            if (ok) { std::memcpy(found, want, bytes); break; }
            // the value that was there: read in one piece, or once more when it is the expected one by now
            u8 again[16] = {};
            if (const auto f = mem_.Read(addr, found, bytes); f != MemFault::None) return Fault(i, f, addr, Access::Read);
            if (!std::memcmp(found, want, bytes)) continue;
            if (!i.sub) break;
            if (const auto f = mem_.Read(addr, again, bytes); f != MemFault::None) return Fault(i, f, addr, Access::Read);
            if (!std::memcmp(found, again, bytes)) break; // (a pair may be read in two halves)
        }
        for (unsigned k = 0; k <= unsigned{i.sub}; ++k) {
            u64 v = 0;
            std::memcpy(&v, found + k * eb, eb);
            WriteX(static_cast<u8>(i.rm + k), v, i.size == 3);
        }
        return commit();
    }

    if (i.op == Op::LoadStoreExcl && i.sub) { // exclusive pairs
        const unsigned eb = 1u << i.size, bytes = 2 * eb;
        const bool wide = i.size == 3;
        const u64 addr = ReadSP(i.rn);
        u8 buf[16] = {};
        if (i.load) {
            if (const auto f = mem_.Read(addr, buf, bytes); f != MemFault::None) return Fault(i, f, addr, Access::Read);
            u64 a = 0, b = 0;
            std::memcpy(&a, buf, eb);
            std::memcpy(&b, buf + eb, eb);
            WriteX(i.rd, a, wide);
            WriteX(i.rt2, b, wide);
            s_.excl_valid = true; s_.excl_addr = addr; s_.excl_size = static_cast<u8>(bytes);
            std::memcpy(s_.excl_value, buf, 16);
            return commit();
        }
        bool ok = s_.excl_valid && s_.excl_addr == addr && s_.excl_size == bytes;
        if (ok) {
            const u64 a = ReadX(i.rd), b = ReadX(i.rt2);
            std::memcpy(buf, &a, eb);
            std::memcpy(buf + eb, &b, eb);
            if (const auto f = mem_.CompareExchange(addr, s_.excl_value, buf, bytes, ok); f != MemFault::None) return Fault(i, f, addr, Access::Write);
        }
        s_.excl_valid = false;
        WriteX(i.rm, ok ? 0 : 1, false);
        return commit();
    }

    if (i.op == Op::LoadStoreExcl) {
        const unsigned bytes = 1u << i.size;
        const bool wide = i.size == 3;
        const u64 addr = ReadSP(i.rn);
        if (i.opc & 4) { // ordered: LDAR/LDLAR/STLR/STLLR (each host access is acquire or release already)
            if (i.load) {
                u64 v;
                if (!load(addr, bytes, v, err)) return err;
                WriteX(i.rd, v, wide);
            } else {
                if (!store(addr, bytes, ReadX(i.rd), err)) return err;
                HostFence(); // before a later LDAR
            }
            return commit();
        }
        if (i.load) {
            u64 v;
            if (!load(addr, bytes, v, err)) return err;
            WriteX(i.rd, v, wide);
            s_.excl_valid = true; s_.excl_addr = addr; s_.excl_size = static_cast<u8>(bytes);
            s_.excl_value[0] = v;
            return commit();
        }
        bool ok = s_.excl_valid && s_.excl_addr == addr && s_.excl_size == bytes;
        if (ok) {
            const u64 v = ReadX(i.rd);
            if (const auto f = mem_.CompareExchange(addr, s_.excl_value, &v, bytes, ok); f != MemFault::None) return Fault(i, f, addr, Access::Write);
        }
        s_.excl_valid = false;
        WriteX(i.rm, ok ? 0 : 1, false);
        return commit();
    }

    if (i.op == Op::LoadStorePair) {
        const unsigned bytes = 1u << i.size;
        const u64 base = ReadSP(i.rn);
        const u64 addr = i.index == Index::PostIndex ? base : base + static_cast<u64>(i.imm);
        const bool wide = i.size == 3;
        if (i.load) {
            u64 a, b;
            if (!load(addr, bytes, a, err) || !load(addr + bytes, bytes, b, err)) return err;
            if (i.sign_extend) { a = static_cast<u64>(SExt(a, 32)); b = static_cast<u64>(SExt(b, 32)); }
            WriteX(i.rd, a, wide || i.sign_extend);
            WriteX(i.rt2, b, wide || i.sign_extend);
        } else if (!store(addr, bytes, ReadX(i.rd), err) || !store(addr + bytes, bytes, ReadX(i.rt2), err)) {
            return err;
        }
        if (i.index != Index::Offset) WriteSP(i.rn, base + static_cast<u64>(i.imm), true);
        return commit();
    }

    // single register, immediate or register offset
    const unsigned bytes = 1u << i.size;
    const u64 base = ReadSP(i.rn);
    u64 addr;
    if (i.op == Op::LoadStoreReg) {
        u64 off = ReadX(i.rm);
        off = ExtendValue(off, i.shift == 3 ? 3 : i.shift, i.amount, true);
        addr = base + off;
    } else {
        addr = i.index == Index::PostIndex ? base : base + static_cast<u64>(i.imm);
    }
    if (i.load) {
        u64 v;
        if (!load(addr, bytes, v, err)) return err;
        if (i.sign_extend) {
            v = static_cast<u64>(SExt(v, bytes * 8));
            WriteX(i.rd, v, i.to_64);
        } else {
            WriteX(i.rd, v, i.size == 3);
        }
    } else if (!store(addr, bytes, ReadX(i.rd), err)) {
        return err;
    }
    if (i.op == Op::LoadStoreImm && i.index != Index::Offset) WriteSP(i.rn, base + static_cast<u64>(i.imm), true);
    return commit();
}

void Interpreter::ReadVBytes(unsigned r, unsigned bytes, u8* out) const {
    std::memcpy(out, &s_.vreg[r][0], bytes > 8 ? 8 : bytes);
    if (bytes > 8) std::memcpy(out + 8, &s_.vreg[r][1], bytes - 8);
}

// A load into a SIMD&FP register writes the low `bytes` and clears everything above.
void Interpreter::WriteVBytes(unsigned r, const u8* in, unsigned bytes) {
    u64 lo = 0, hi = 0;
    std::memcpy(&lo, in, bytes > 8 ? 8 : bytes);
    if (bytes > 8) std::memcpy(&hi, in + 8, bytes - 8);
    s_.vreg[r][0] = lo;
    s_.vreg[r][1] = hi;
}

HaltInfo Interpreter::ExecFp(const Inst& i) {
    using namespace fp;
    HaltInfo none;
    auto halt = [&](Halt r, const char* what) {
        HaltInfo h;
        h.reason = r;
        h.word = i.raw;
        h.what = what;
        return h;
    };
    const bool half = i.ftype == 3;
    // Without FEAT_FP16 (the Switch's A57) the only half-precision data-processing instructions are
    // FCVT to/from half; SCVTF/UCVTF/FCVT*/FMOV with a half operand are FEAT_FP16 too.
    if (half && !features.fp16 && !(i.op == Op::FpData1 && (i.opc == 4 || i.opc == 5 || i.opc == 7)))
        return halt(Halt::Undefined, "half-precision arithmetic (FEAT_FP16 not enabled)");
    const Fmt f = i.ftype == 0 ? Fmt::Single : (i.ftype == 1 ? Fmt::Double : Fmt::Half);
    const u64 emask = TotalBits(f) == 64 ? ~u64{0} : (u64{1} << TotalBits(f)) - 1;
    Ctx c;
    c.fpcr = s_.fpcr;
    auto rd_ = [&](unsigned r) { return s_.vreg[r][0] & emask; };
    auto wr = [&](unsigned r, u64 val) { s_.vreg[r][0] = val & emask; s_.vreg[r][1] = 0; };
    auto finish = [&] {
        s_.fpsr |= c.flags & kFpsrMask;
        s_.pc += 4;
        return none;
    };
    auto setnzcv = [&](u8 nzcv) { s_.n = nzcv & 8; s_.z = nzcv & 4; s_.c = nzcv & 2; s_.v = nzcv & 1; };
    switch (i.op) {
    case Op::FpData1: {
        const u64 a = rd_(i.rn);
        switch (i.opc) {
        case 0: wr(i.rd, a); break;
        case 1: wr(i.rd, Abs(f, a)); break;
        case 2: wr(i.rd, Neg(f, a)); break;
        case 3: wr(i.rd, Sqrt(f, a, c)); break;
        case 4: case 5: case 7: {
            const u32 dst = i.opc & 3;
            const Fmt to = dst == 0 ? Fmt::Single : (dst == 1 ? Fmt::Double : Fmt::Half);
            const u64 m = TotalBits(to) == 64 ? ~u64{0} : (u64{1} << TotalBits(to)) - 1;
            s_.vreg[i.rd][0] = Convert(f, to, a, c) & m;
            s_.vreg[i.rd][1] = 0;
            break;
        }
        case 8: wr(i.rd, RoundInt(f, a, Rnd::Nearest, false, c)); break;
        case 9: wr(i.rd, RoundInt(f, a, Rnd::PlusInf, false, c)); break;
        case 10: wr(i.rd, RoundInt(f, a, Rnd::MinusInf, false, c)); break;
        case 11: wr(i.rd, RoundInt(f, a, Rnd::Zero, false, c)); break;
        case 12: wr(i.rd, RoundInt(f, a, Rnd::TieAway, false, c)); break;
        case 14: wr(i.rd, RoundInt(f, a, c.rmode(), true, c)); break;
        case 15: wr(i.rd, RoundInt(f, a, c.rmode(), false, c)); break;
        default: return halt(Halt::Unsupported, i.name);
        }
        return finish();
    }
    case Op::FpCompare: {
        const u64 a = rd_(i.rn), b = i.sub ? 0 : rd_(i.rm);
        setnzcv(Compare(f, a, b, i.n, c));
        return finish();
    }
    case Op::FpCondCmp: {
        if (CondHolds(i.cond)) setnzcv(Compare(f, rd_(i.rn), rd_(i.rm), i.n, c));
        else setnzcv(static_cast<u8>(i.imm));
        return finish();
    }
    case Op::FpImm: {
        const u32 b = static_cast<u32>(i.imm);
        const u64 sign = b >> 7, b6 = (b >> 6) & 1, hi2 = (b >> 4) & 3, lo4 = b & 15;
        u64 bits;
        switch (f) {
        case Fmt::Half: bits = (sign << 15) | ((b6 ^ 1) << 14) | ((b6 ? 3u : 0u) << 12) | (hi2 << 10) | (lo4 << 6); break;
        case Fmt::Single: bits = (sign << 31) | ((b6 ^ 1) << 30) | ((b6 ? 31u : 0u) << 25) | (hi2 << 23) | (lo4 << 19); break;
        default: bits = (sign << 63) | ((b6 ^ 1) << 62) | ((b6 ? 255ull : 0ull) << 54) | (hi2 << 52) | (lo4 << 48); break;
        }
        wr(i.rd, bits);
        return finish();
    }
    case Op::FpData2: {
        const u64 a = rd_(i.rn), b = rd_(i.rm);
        u64 r;
        switch (i.opc) {
        case 0: r = Mul(f, a, b, c); break;
        case 1: r = Div(f, a, b, c); break;
        case 2: r = Add(f, a, b, c); break;
        case 3: r = Sub(f, a, b, c); break;
        case 4: r = Max(f, a, b, c); break;
        case 5: r = Min(f, a, b, c); break;
        case 6: r = MaxNum(f, a, b, c); break;
        case 7: r = MinNum(f, a, b, c); break;
        default: r = Neg(f, Mul(f, a, b, c)); break; // FNMUL
        }
        wr(i.rd, r);
        return finish();
    }
    case Op::FpCondSel:
        wr(i.rd, CondHolds(i.cond) ? rd_(i.rn) : rd_(i.rm));
        return finish();
    case Op::FpData3: {
        u64 opa = rd_(i.ra), op1 = rd_(i.rn);
        const u64 op2 = rd_(i.rm);
        if (i.opc & 2) opa = Neg(f, opa);                 // FNMADD, FNMSUB: negate the addend
        if (i.opc == 1 || i.opc == 2) op1 = Neg(f, op1);  // FMSUB, FNMADD: negate the first multiplicand
        wr(i.rd, MulAdd(f, opa, op1, op2, c));
        return finish();
    }
    case Op::FpConv: {
        const unsigned intbits = i.sf ? 64 : 32;
        const unsigned rmode = i.opc >> 3, opcode = i.opc & 7;
        if (i.ftype == 2) { // FMOV Xd, Vn.D[1] / FMOV Vd.D[1], Xn
            if (opcode == 6) WriteX(i.rd, s_.vreg[i.rn][1], true);
            else s_.vreg[i.rd][1] = ReadX(i.rn);
            return finish();
        }
        if (i.sub) { // fixed-point
            if (rmode == 0) wr(i.rd, FromFixed(f, ReadX(i.rn), i.fbits, opcode == 3, intbits, c.rmode(), c));
            else WriteX(i.rd, ToFixed(f, rd_(i.rn), i.fbits, opcode == 1, intbits, Rnd::Zero, c), i.sf);
            return finish();
        }
        if (rmode == 0 && opcode == 6) { // FMOV general <- FP: zero-extends the element
            WriteX(i.rd, rd_(i.rn), i.sf);
            return finish();
        }
        if (rmode == 0 && opcode == 7) { // FMOV FP <- general
            wr(i.rd, ReadX(i.rn));
            return finish();
        }
        if (rmode == 0 && (opcode == 2 || opcode == 3)) { // SCVTF / UCVTF
            wr(i.rd, FromFixed(f, ReadX(i.rn), 0, opcode == 3, intbits, c.rmode(), c));
            return finish();
        }
        Rnd mode;
        bool uns = opcode & 1;
        if (rmode == 0) mode = opcode >= 4 ? Rnd::TieAway : Rnd::Nearest;
        else if (rmode == 1) mode = Rnd::PlusInf;
        else if (rmode == 2) mode = Rnd::MinusInf;
        else mode = Rnd::Zero;
        WriteX(i.rd, ToFixed(f, rd_(i.rn), 0, uns, intbits, mode, c), i.sf);
        return finish();
    }
    default: return halt(Halt::Unsupported, "unhandled floating-point op");
    }
}

} // namespace nexus::cpu
