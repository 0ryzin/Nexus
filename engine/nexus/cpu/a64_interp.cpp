// SPDX-License-Identifier: GPL-3.0-or-later
#include "cpu/a64_interp.h"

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
constexpr u32 kCntvctEl0 = SysReg(3, 3, 14, 0, 2);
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

    switch (i.op) {
    case Op::Undefined: return halt(Halt::Undefined, i.name);
    case Op::Unsupported: return halt(Halt::Unsupported, i.name);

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
    case Op::DataProc2: {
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
    case Op::Barrier: return done(); // no other thread can observe ordering in this interpreter
    case Op::ClearExcl: s_.excl_valid = false; return done();
    case Op::Mrs: {
        u64 v;
        switch (static_cast<u32>(i.imm)) {
        case kTpidrEl0: v = s_.tpidr_el0; break;
        case kTpidrroEl0: v = s_.tpidrro_el0; break;
        case kCntfrqEl0: v = s_.cntfrq_el0; break;
        case kCntvctEl0: v = s_.cntvct_el0; break;
        case kNzcv: v = (static_cast<u64>(s_.n) << 31) | (static_cast<u64>(s_.z) << 30) | (static_cast<u64>(s_.c) << 29) | (static_cast<u64>(s_.v) << 28); break;
        case kFpcr: v = s_.fpcr; break;
        case kFpsr: v = s_.fpsr; break;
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
        case kFpcr: s_.fpcr = static_cast<u32>(v); break;
        case kFpsr: s_.fpsr = static_cast<u32>(v); break;
        default: return halt(Halt::Unsupported, "msr (system register not implemented or read-only at EL0)");
        }
        return done();
    }

    case Op::LoadLiteral:
    case Op::LoadStorePair:
    case Op::LoadStoreImm:
    case Op::LoadStoreReg:
    case Op::LoadStoreExcl: return ExecLoadStore(i);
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

    if (i.op == Op::LoadStoreExcl) {
        const unsigned bytes = 1u << i.size;
        const bool wide = i.size == 3;
        const u64 addr = ReadSP(i.rn);
        if (i.opc & 4) { // ordered: LDAR/LDLAR/STLR/STLLR behave as plain accesses here
            if (i.load) {
                u64 v;
                if (!load(addr, bytes, v, err)) return err;
                WriteX(i.rd, v, wide);
            } else if (!store(addr, bytes, ReadX(i.rd), err)) return err;
            return commit();
        }
        if (i.load) {
            u64 v;
            if (!load(addr, bytes, v, err)) return err;
            WriteX(i.rd, v, wide);
            s_.excl_valid = true; s_.excl_addr = addr; s_.excl_size = static_cast<u8>(bytes);
            return commit();
        }
        const bool ok = s_.excl_valid && s_.excl_addr == addr && s_.excl_size == bytes;
        if (ok && !store(addr, bytes, ReadX(i.rd), err)) return err;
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

} // namespace nexus::cpu
