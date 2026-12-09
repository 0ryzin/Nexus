// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS AArch32 reference interpreter: A32 (ARM state) integer instructions. Original NEXUS code
// written from the Arm ARM (A32 encoding tables A5.x and the instruction pseudocode).
//
// Every handler validates the encoding (UNDEFINED / UNPREDICTABLE forms are reported, never run),
// then returns Ok(name) when classifying, then executes. EL0 only: privileged forms (exception
// returns, user-register LDM/STM, CPS with mode change, SRS/RFE, HVC/SMC) report Unsupported.
#include "cpu/a32_interp.h"

#include <cstring>

namespace nexus::cpu {

namespace {

constexpr u32 Bits(u32 w, unsigned hi, unsigned lo) { return (w >> lo) & ((hi - lo == 31) ? ~0u : ((1u << (hi - lo + 1)) - 1)); }
constexpr bool Bit(u32 w, unsigned b) { return (w >> b) & 1; }
// Pattern over the 32 instruction bits, most significant first ('0', '1', 'x'); spaces ignored.
constexpr bool P(u32 w, const char* pat) {
    int b = 31;
    for (const char* c = pat; *c; ++c) {
        if (*c == ' ') continue;
        if (*c != 'x' && static_cast<u32>(*c - '0') != ((w >> b) & 1)) return false;
        --b;
    }
    return true;
}
constexpr u32 Ror32(u32 v, unsigned r) { r &= 31; return r ? (v >> r) | (v << (32 - r)) : v; }
u32 Sat(i64 v, unsigned bits, bool& sat) { // signed saturate to `bits`
    const i64 hi = (i64{1} << (bits - 1)) - 1, lo = -(i64{1} << (bits - 1));
    if (v > hi) { sat = true; return static_cast<u32>(hi); }
    if (v < lo) { sat = true; return static_cast<u32>(lo); }
    return static_cast<u32>(v);
}
u32 USat(i64 v, unsigned bits, bool& sat) {
    const i64 hi = bits >= 32 ? 0xFFFFFFFFll : (i64{1} << bits) - 1;
    if (v > hi) { sat = true; return static_cast<u32>(hi); }
    if (v < 0) { sat = true; return 0; }
    return static_cast<u32>(v);
}

} // namespace

struct A32Exec {
    A32Interpreter& I;
    State& s;
    GuestMemory& m;
    const u32 w;
    const bool exec;
    const u32 pc;      // address of this instruction
    u32 next;          // address of the next instruction (changed by branches)

    A32Exec(A32Interpreter& in, u32 word) : I(in), s(in.s_), m(in.mem_), w(word), exec(in.exec_), pc(static_cast<u32>(in.s_.pc)), next(pc + 4) {}

    // ---------------- results ----------------
    HaltInfo Ok(const char* name) { HaltInfo h; h.reason = Halt::None; h.word = w; h.what = name; return h; }
    HaltInfo Undef() { HaltInfo h; h.reason = Halt::Undefined; h.word = w; h.what = "undefined"; return h; }
    // UNPREDICTABLE encodings (register 15 where not allowed, should-be-zero/one fields, overlapping
    // writeback): reported as undefined; "what" says which, so tests can tell them from UNDEFINED.
    HaltInfo Unpred() { HaltInfo h; h.reason = Halt::Undefined; h.word = w; h.what = "unpredictable"; return h; }
    HaltInfo Unsup(const char* what) { HaltInfo h; h.reason = Halt::Unsupported; h.word = w; h.what = what; return h; }
    HaltInfo Fault(MemFault f, u32 addr, Access a) {
        HaltInfo h;
        h.reason = Halt::MemoryFault; h.word = w; h.addr = addr; h.fault = f; h.access = a;
        h.what = a == Access::Write ? "store" : "load";
        return h;
    }

    // ---------------- registers and flags ----------------
    u32 R(unsigned n) const { return n == 15 ? pc + 8 : static_cast<u32>(s.x[n]); }
    void W(unsigned n, u32 v) { s.x[n] = v; } // n != 15 (callers handle the PC)
    void SetNZ(u32 r) { s.n = r >> 31; s.z = r == 0; }
    // PC writes
    void BranchWritePC(u32 a) { next = a & ~3u; }
    bool BXWritePC(u32 a) { // false: UNPREDICTABLE target (ARM state with bit 1 set)
        if (a & 1) { s.thumb = true; next = a & ~1u; return true; }
        if (a & 2) return false;
        next = a;
        return true;
    }

    bool CondPassed(u32 cond) const {
        bool r;
        switch (cond >> 1) {
        case 0: r = s.z; break;
        case 1: r = s.c; break;
        case 2: r = s.n; break;
        case 3: r = s.v; break;
        case 4: r = s.c && !s.z; break;
        case 5: r = s.n == s.v; break;
        case 6: r = s.n == s.v && !s.z; break;
        default: r = true; break;
        }
        return (cond & 1) && cond != 15 ? !r : r;
    }

    // Shift_C (A8.4.3). type: 0 LSL, 1 LSR, 2 ASR, 3 ROR (amount 0 with RRX handled by caller).
    static u32 ShiftC(u32 v, unsigned type, unsigned amount, bool cin, bool& cout) {
        cout = cin;
        if (amount == 0) return v;
        switch (type) {
        case 0:
            if (amount >= 33) { cout = false; return 0; }
            if (amount == 32) { cout = v & 1; return 0; }
            cout = (v >> (32 - amount)) & 1;
            return v << amount;
        case 1:
            if (amount >= 33) { cout = false; return 0; }
            if (amount == 32) { cout = v >> 31; return 0; }
            cout = (v >> (amount - 1)) & 1;
            return v >> amount;
        case 2:
            if (amount >= 32) { cout = v >> 31; return (v >> 31) ? ~0u : 0; }
            cout = (v >> (amount - 1)) & 1;
            return static_cast<u32>(static_cast<i32>(v) >> amount);
        default: {
            const u32 r = Ror32(v, amount);
            cout = r >> 31;
            return r;
        }
        }
    }
    // Immediate shift (DecodeImmShift): LSR/ASR #0 mean 32, ROR #0 is RRX.
    u32 ImmShiftC(u32 v, unsigned type, unsigned imm5, bool& cout) const {
        if (type == 3 && imm5 == 0) { cout = v & 1; return (v >> 1) | (u32{s.c} << 31); }
        const unsigned amount = (type == 1 || type == 2) && imm5 == 0 ? 32 : imm5;
        return ShiftC(v, type, amount, s.c, cout);
    }
    // A32ExpandImm_C
    u32 ExpandImmC(u32 imm12, bool& cout) const {
        const u32 v = Ror32(imm12 & 0xFF, 2 * (imm12 >> 8));
        cout = (imm12 >> 8) ? (v >> 31) : s.c;
        return v;
    }
    static u32 AddWithCarry(u32 x, u32 y, bool cin, bool& c, bool& v) {
        const u64 us = u64{x} + y + cin;
        const i64 ss = i64{static_cast<i32>(x)} + static_cast<i32>(y) + cin;
        const u32 r = static_cast<u32>(us);
        c = (us >> 32) & 1;
        v = ss != static_cast<i32>(r);
        return r;
    }

    // ---------------- memory ----------------
    template <typename T> MemFault Ld(u32 a, T& v) { return m.ReadValue(a, v); }
    template <typename T> MemFault St(u32 a, T v) { return m.WriteValue(a, v); }

    // ---------------- dispatch ----------------
    HaltInfo Exec();
    HaltInfo DataProc();
    HaltInfo DataProcImm();
    HaltInfo Misc();
    HaltInfo HalfMul();
    HaltInfo Multiply();
    HaltInfo Sync();
    HaltInfo ExtraLoadStore();
    HaltInfo LoadStore();
    HaltInfo Media();
    HaltInfo BlockTransfer();
    HaltInfo Branch();
    HaltInfo Coproc();
    HaltInfo Unconditional();
};

// Data-processing (register and register-shifted register), A5.2.1 / A5.2.2, and immediate A5.2.3.
// op: 0 AND 1 EOR 2 SUB 3 RSB 4 ADD 5 ADC 6 SBC 7 RSC 8 TST 9 TEQ 10 CMP 11 CMN 12 ORR 13 MOV 14 BIC 15 MVN
static const char* const kDpNames[16] = {"and", "eor", "sub", "rsb", "add", "adc", "sbc", "rsc",
                                         "tst", "teq", "cmp", "cmn", "orr", "mov", "bic", "mvn"};

static HaltInfo DoDp(A32Exec& e, unsigned op, bool S, unsigned rn, unsigned rd, u32 shifted, bool shifter_c, bool reg_shift) {
    const bool test = op >= 8 && op <= 11;
    if (test && !S) return e.Undef(); // handled by the caller's table, kept as a guard
    // Rd == PC with S: SUBS PC, LR etc. (exception return) is not available at EL0.
    if (rd == 15 && S && !test) return e.Unsup("exception return (data-processing to PC with S)");
    if (reg_shift && (rd == 15 || rn == 15)) return e.Unpred(); // UNPREDICTABLE with register shift
    if (!e.exec) return e.Ok(kDpNames[op]);
    const u32 a = e.R(rn);
    u32 r = 0;
    bool c = shifter_c, v = e.s.v, logical = true;
    switch (op) {
    case 0: case 8: r = a & shifted; break;
    case 1: case 9: r = a ^ shifted; break;
    case 2: case 10: r = A32Exec::AddWithCarry(a, ~shifted, true, c, v); logical = false; break;
    case 3: r = A32Exec::AddWithCarry(~a, shifted, true, c, v); logical = false; break;
    case 4: case 11: r = A32Exec::AddWithCarry(a, shifted, false, c, v); logical = false; break;
    case 5: r = A32Exec::AddWithCarry(a, shifted, e.s.c, c, v); logical = false; break;
    case 6: r = A32Exec::AddWithCarry(a, ~shifted, e.s.c, c, v); logical = false; break;
    case 7: r = A32Exec::AddWithCarry(~a, shifted, e.s.c, c, v); logical = false; break;
    case 12: r = a | shifted; break;
    case 13: r = shifted; break;
    case 14: r = a & ~shifted; break;
    default: r = ~shifted; break;
    }
    if (!test) {
        if (rd == 15) {
            // ALUWritePC: in ARM state this is an interworking branch (BXWritePC).
            if (!e.BXWritePC(r)) return e.Unsup("data-processing write to PC with bit 1 set (UNPREDICTABLE)");
        } else {
            e.W(rd, r);
        }
    }
    if (S) {
        e.SetNZ(r);
        e.s.c = c;
        if (!logical) e.s.v = v;
    }
    return e.Ok(kDpNames[op]);
}

HaltInfo A32Exec::DataProc() {
    const unsigned op = Bits(w, 24, 21), rn = Bits(w, 19, 16), rd = Bits(w, 15, 12), rm = Bits(w, 3, 0);
    const bool S = Bit(w, 20);
    if ((op == 13 || op == 15) && rn != 0) return Unpred(); // MOV/MVN: Rn is (0)(0)(0)(0)
    if (op >= 8 && op <= 11 && rd != 0) return Unpred();   // TST/TEQ/CMP/CMN: Rd is (0)(0)(0)(0)
    bool c;
    u32 shifted;
    if (!Bit(w, 4)) { // register, immediate shift
        // Rm == PC with a shift other than LSL #0: LLVM's disassembler flags this as UNPREDICTABLE
        // (potentially undefined); NEXUS follows it. Compilers do not produce it.
        if (rm == 15 && Bits(w, 11, 5) != 0) return Unpred();
        if (!exec) return DoDp(*this, op, S, rn, rd, 0, false, false);
        shifted = ImmShiftC(R(rm), Bits(w, 6, 5), Bits(w, 11, 7), c);
        return DoDp(*this, op, S, rn, rd, shifted, c, false);
    }
    // register-shifted register
    const unsigned rs = Bits(w, 11, 8);
    if (rm == 15 || rs == 15) return Unpred();
    if (!exec) return DoDp(*this, op, S, rn, rd, 0, false, true);
    shifted = ShiftC(R(rm), Bits(w, 6, 5), R(rs) & 0xFF, s.c, c);
    return DoDp(*this, op, S, rn, rd, shifted, c, true);
}

HaltInfo A32Exec::DataProcImm() {
    const unsigned op = Bits(w, 24, 21), rn = Bits(w, 19, 16), rd = Bits(w, 15, 12);
    const bool S = Bit(w, 20);
    if ((op == 13 || op == 15) && rn != 0) return Unpred();
    if (op >= 8 && op <= 11 && rd != 0) return Unpred();
    // ADR is ADD/SUB with Rn == PC: the PC reads Align(PC, 4), which R(15) already is in ARM state.
    bool c;
    const u32 imm = ExpandImmC(Bits(w, 11, 0), c);
    return DoDp(*this, op, S, rn, rd, imm, c, false);
}

} // namespace nexus::cpu

namespace nexus::cpu {

// Miscellaneous (A5.2.12): MRS/MSR (application level), BX, BXJ, BLX (register), CLZ, saturating
// add/subtract, BKPT; ERET/HVC/SMC and banked/system forms are privileged.
HaltInfo A32Exec::Misc() {
    const unsigned op2 = Bits(w, 6, 4), op = Bits(w, 22, 21);
    const unsigned rd = Bits(w, 15, 12), rm = Bits(w, 3, 0), rn = Bits(w, 19, 16);
    switch (op2) {
    case 0:
        if (Bit(w, 9)) return Unsup("MRS/MSR (banked register)");
        if (!(op & 1)) { // MRS
            if (Bit(w, 22)) return Unsup("MRS SPSR");
            if (Bits(w, 19, 16) != 15 || Bits(w, 11, 0) != 0 || rd == 15) return Unpred();
            if (!exec) return Ok("mrs");
            // APSR as read at EL0: NZCVQ, GE; mode bits read as User (0b10000); state bits as zero.
            W(rd, (u32{s.n} << 31) | (u32{s.z} << 30) | (u32{s.c} << 29) | (u32{s.v} << 28) | (u32{s.q} << 27) |
                      (u32{s.ge} << 16) | 0x10);
            return Ok("mrs");
        }
        if (op == 1) { // MSR APSR_<bits>, Rn
            const unsigned mask = Bits(w, 19, 18);
            if (Bits(w, 17, 16) != 0) return Unsup("MSR CPSR (system level)");
            if (mask == 0 || Bits(w, 15, 8) != 0xF0 || rm == 15) return Unpred();
            if (!exec) return Ok("msr");
            const u32 v = R(rm);
            if (mask & 2) { s.n = v >> 31; s.z = (v >> 30) & 1; s.c = (v >> 29) & 1; s.v = (v >> 28) & 1; s.q = (v >> 27) & 1; }
            if (mask & 1) s.ge = (v >> 16) & 15;
            return Ok("msr");
        }
        return Unsup("MSR SPSR / system level");
    case 1:
        if (op == 1) { // BX
            if (Bits(w, 19, 8) != 0xFFF) return Unpred();
            if (!exec) return Ok("bx");
            if (!BXWritePC(R(rm))) return Unsup("BX to an ARM address with bit 1 set (UNPREDICTABLE)");
            return Ok("bx");
        }
        if (op == 3) { // CLZ
            if (Bits(w, 19, 16) != 15 || Bits(w, 11, 8) != 15 || rd == 15 || rm == 15) return Unpred();
            if (!exec) return Ok("clz");
            const u32 v = R(rm);
            W(rd, v ? static_cast<u32>(__builtin_clz(v)) : 32);
            return Ok("clz");
        }
        return Undef();
    case 2:
        if (op != 1) return Undef();
        if (Bits(w, 19, 8) != 0xFFF) return Unpred();
        // BXJ: no Jazelle acceleration (ARMv8), so it behaves as BX.
        if (!exec) return Ok("bxj");
        if (rm == 15) return Unsup("BXJ PC (UNPREDICTABLE)");
        if (!BXWritePC(R(rm))) return Unsup("BXJ to an ARM address with bit 1 set (UNPREDICTABLE)");
        return Ok("bxj");
    case 3:
        if (op != 1) return Undef();
        if (Bits(w, 19, 8) != 0xFFF || rm == 15) return Unpred();
        if (!exec) return Ok("blx");
        {
            const u32 target = R(rm);
            W(14, pc + 4);
            if (!BXWritePC(target)) return Unsup("BLX to an ARM address with bit 1 set (UNPREDICTABLE)");
        }
        return Ok("blx");
    case 4: { // CRC32{B,H,W}, CRC32C{B,H,W} (ARMv8): cccc 0001 0sz0 nnnn dddd 00C0 0100 mmmm
        static const char* const n[2][3] = {{"crc32b", "crc32h", "crc32w"}, {"crc32cb", "crc32ch", "crc32cw"}};
        const unsigned sz = op;
        const bool cc = Bit(w, 9);
        if (sz == 3 || Bit(w, 8) || Bits(w, 11, 10)) return Undef();
        if (rd == 15 || rn == 15 || rm == 15 || Bits(w, 31, 28) != 14) return Unpred();
        if (!exec) return Ok(n[cc][sz]);
        // Reflected CRC with the reflected polynomials (CRC-32 0xEDB88320, CRC-32C 0x82F63B78), as A64.
        u32 acc = R(rn);
        const u32 val = R(rm);
        const u32 poly = cc ? 0x82F63B78u : 0xEDB88320u;
        for (unsigned i = 0; i < (8u << sz); ++i) {
            const u32 bit = (acc ^ (val >> i)) & 1;
            acc = (acc >> 1) ^ (bit ? poly : 0);
        }
        W(rd, acc);
        return Ok(n[cc][sz]);
    }
    case 5: { // QADD QSUB QDADD QDSUB: Rd = sat(Rm +/- [sat(2*]Rn[)])
        static const char* const n[4] = {"qadd", "qsub", "qdadd", "qdsub"};
        if (Bits(w, 11, 8) != 0 || rd == 15 || rn == 15 || rm == 15) return Unpred();
        if (!exec) return Ok(n[op]);
        bool sat = false;
        i64 b = static_cast<i32>(R(rn));
        if (op & 2) b = static_cast<i32>(Sat(2 * b, 32, sat));
        const i64 a = static_cast<i32>(R(rm));
        W(rd, Sat(op & 1 ? a - b : a + b, 32, sat));
        if (sat) s.q = true;
        return Ok(n[op]);
    }
    case 6:
        return op == 3 ? Unsup("ERET") : Undef();
    case 7:
        if (op == 1) { // BKPT
            if (Bits(w, 31, 28) != 14) return Unpred(); // BKPT must be unconditional (AL)
            if (!exec) return Ok("bkpt");
            HaltInfo h;
            h.reason = Halt::Brk;
            h.word = w;
            h.imm = (Bits(w, 19, 8) << 4) | Bits(w, 3, 0);
            h.what = "bkpt";
            return h;
        }
        if (op == 0) return Unsup("HLT (halting debug)");
        if (op == 2) return Unsup("HVC");
        if (op == 3) return Unsup("SMC");
        return Undef();
    default: return Undef();
    }
}

// Halfword multiply and multiply accumulate (A5.2.7): SMLA<x><y>, SMLAW<y>, SMULW<y>, SMLAL<x><y>, SMUL<x><y>.
HaltInfo A32Exec::HalfMul() {
    const unsigned op1 = Bits(w, 22, 21), rd = Bits(w, 19, 16), ra = Bits(w, 15, 12), rm = Bits(w, 11, 8), rn = Bits(w, 3, 0);
    const bool x = Bit(w, 5), y = Bit(w, 6);
    if (rd == 15 || rm == 15 || rn == 15) return Unpred();
    auto half = [](u32 v, bool top) { return static_cast<i64>(static_cast<i16>(top ? v >> 16 : v)); };
    switch (op1) {
    case 0: { // SMLA<x><y>
        if (ra == 15) return Unpred();
        if (!exec) return Ok("smla");
        const i64 r = half(R(rn), x) * half(R(rm), y) + static_cast<i32>(R(ra));
        W(rd, static_cast<u32>(r));
        if (r != static_cast<i32>(r)) s.q = true;
        return Ok("smla");
    }
    case 1:
        if (!x) { // SMLAW<y>
            if (ra == 15) return Unpred();
            if (!exec) return Ok("smlaw");
            const i64 r = (static_cast<i64>(static_cast<i32>(R(rn))) * half(R(rm), y) + (static_cast<i64>(static_cast<i32>(R(ra))) << 16)) >> 16;
            W(rd, static_cast<u32>(r));
            if (r != static_cast<i32>(r)) s.q = true;
            return Ok("smlaw");
        }
        if (ra != 0) return Unpred(); // SMULW<y>
        if (!exec) return Ok("smulw");
        W(rd, static_cast<u32>((static_cast<i64>(static_cast<i32>(R(rn))) * half(R(rm), y)) >> 16));
        return Ok("smulw");
    case 2: { // SMLAL<x><y>: RdHi = Rd field, RdLo = Ra field
        if (ra == 15 || ra == rd) return Unpred();
        if (!exec) return Ok("smlal");
        const u64 acc = (u64{R(rd)} << 32) | R(ra);
        const u64 r = acc + static_cast<u64>(half(R(rn), x) * half(R(rm), y));
        W(ra, static_cast<u32>(r));
        W(rd, static_cast<u32>(r >> 32));
        return Ok("smlal");
    }
    default: // SMUL<x><y>
        if (ra != 0) return Unpred();
        if (!exec) return Ok("smul");
        W(rd, static_cast<u32>(half(R(rn), x) * half(R(rm), y)));
        return Ok("smul");
    }
}

// Multiply and multiply accumulate (A5.2.5).
HaltInfo A32Exec::Multiply() {
    const unsigned op = Bits(w, 23, 21), rd = Bits(w, 19, 16), ra = Bits(w, 15, 12), rm = Bits(w, 11, 8), rn = Bits(w, 3, 0);
    const bool S = Bit(w, 20);
    if (rd == 15 || rm == 15 || rn == 15) return Unpred();
    switch (op) {
    case 0: // MUL
        if (ra != 0) return Unpred();
        if (!exec) return Ok("mul");
        W(rd, R(rn) * R(rm));
        if (S) SetNZ(R(rd));
        return Ok("mul");
    case 1: // MLA
        if (ra == 15) return Unpred();
        if (!exec) return Ok("mla");
        W(rd, R(rn) * R(rm) + R(ra));
        if (S) SetNZ(R(rd));
        return Ok("mla");
    case 2: { // UMAAL (no S form)
        if (S) return Undef(); // op 0101: unallocated
        if (ra == 15 || ra == rd) return Unpred();
        if (!exec) return Ok("umaal");
        const u64 r = u64{R(rn)} * R(rm) + R(rd) + R(ra);
        W(ra, static_cast<u32>(r));
        W(rd, static_cast<u32>(r >> 32));
        return Ok("umaal");
    }
    case 3: // MLS (no S form)
        if (S) return Undef(); // op 0111: unallocated
        if (ra == 15) return Unpred();
        if (!exec) return Ok("mls");
        W(rd, R(ra) - R(rn) * R(rm));
        return Ok("mls");
    default: { // 4 UMULL 5 UMLAL 6 SMULL 7 SMLAL; RdHi = rd, RdLo = ra
        static const char* const n[4] = {"umull", "umlal", "smull", "smlal"};
        if (ra == 15 || ra == rd) return Unpred();
        const char* name = n[op - 4];
        if (!exec) return Ok(name);
        u64 r;
        if (op < 6) r = u64{R(rn)} * R(rm);
        else r = static_cast<u64>(static_cast<i64>(static_cast<i32>(R(rn))) * static_cast<i32>(R(rm)));
        if (op & 1) r += (u64{R(rd)} << 32) | R(ra);
        W(ra, static_cast<u32>(r));
        W(rd, static_cast<u32>(r >> 32));
        if (S) { s.n = r >> 63; s.z = r == 0; }
        return Ok(name);
    }
    }
}

// Synchronization primitives (A5.2.10) with the ARMv8 load-acquire / store-release forms.
// bits 22:21 size (00 word, 01 doubleword, 10 byte, 11 halfword), 20 L, 9:8: 00 LDA/STL,
// 10 acquire/release exclusive, 11 exclusive. SWP/SWPB are not part of ARMv8 (UNDEFINED).
HaltInfo A32Exec::Sync() {
    if (!Bit(w, 23)) return Undef(); // SWP, SWPB
    const unsigned sz = Bits(w, 22, 21), rn = Bits(w, 19, 16), rd = Bits(w, 15, 12), rt = Bits(w, 3, 0), kind = Bits(w, 9, 8);
    const bool L = Bit(w, 20);
    if (kind == 1) return Undef();
    if (Bits(w, 11, 10) != 3) return Unpred();
    static const unsigned bytes[4] = {4, 8, 1, 2};
    const unsigned nb = bytes[sz];
    const bool exclusive = kind != 0;
    static const char* const ld[3][4] = {{"lda", "?", "ldab", "ldah"}, {"ldaex", "ldaexd", "ldaexb", "ldaexh"}, {"ldrex", "ldrexd", "ldrexb", "ldrexh"}};
    static const char* const st[3][4] = {{"stl", "?", "stlb", "stlh"}, {"stlex", "stlexd", "stlexb", "stlexh"}, {"strex", "strexd", "strexb", "strexh"}};
    const unsigned ki = kind == 0 ? 0 : kind - 1;
    if (!exclusive && sz == 1) return Undef(); // no LDAD/STLD
    if (rn == 15) return Unpred();
    if (L) {
        if (Bits(w, 3, 0) != 15) return Unpred();          // Rt2 field (0..3) is (1)(1)(1)(1) for loads
        const unsigned t = rd;
        if (t == 15 || (sz == 1 && (t & 1 || t == 14))) return Unpred();
        const char* name = ld[ki][sz];
        if (!exec) return Ok(name);
        const u32 a = R(rn);
        if (a & (nb - 1)) return Fault(MemFault::Alignment, a, Access::Read);
        u8 buf[8];
        if (const auto f = m.Read(a, buf, nb); f != MemFault::None) return Fault(f, a, Access::Read);
        u64 v = 0;
        std::memcpy(&v, buf, nb);
        if (sz == 1) { W(t, static_cast<u32>(v)); W(t + 1, static_cast<u32>(v >> 32)); }
        else W(t, static_cast<u32>(v));
        if (exclusive) { s.excl_valid = true; s.excl_addr = a; s.excl_size = static_cast<u8>(nb); }
        return Ok(name);
    }
    // stores: Rd = status (exclusive) or (1)(1)(1)(1) for STL
    if (!exclusive && rd != 15) return Unpred();
    if (rt == 15 || (sz == 1 && (rt & 1 || rt == 14))) return Unpred();
    if (exclusive && (rd == 15 || rd == rn || rd == rt || (sz == 1 && rd == rt + 1))) return Unpred();
    const char* name = st[ki][sz];
    if (!exec) return Ok(name);
    const u32 a = R(rn);
    if (a & (nb - 1)) return Fault(MemFault::Alignment, a, Access::Write);
    u64 v = sz == 1 ? (u64{R(rt + 1)} << 32) | R(rt) : R(rt);
    if (exclusive) {
        const bool pass = s.excl_valid && s.excl_addr == a && s.excl_size == nb;
        s.excl_valid = false;
        if (!pass) { W(rd, 1); return Ok(name); }
    }
    if (const auto f = m.Write(a, &v, nb); f != MemFault::None) return Fault(f, a, Access::Write);
    if (exclusive) W(rd, 0);
    return Ok(name);
}

} // namespace nexus::cpu

namespace nexus::cpu {

// Extra load/store (A5.2.8, A5.2.9): STRH LDRH LDRD LDRSB STRD LDRSH and the unprivileged
// STRHT LDRHT LDRSBT LDRSHT (at EL0 they access memory exactly like the normal forms).
HaltInfo A32Exec::ExtraLoadStore() {
    const bool P = Bit(w, 24), U = Bit(w, 23), I = Bit(w, 22), Wb = Bit(w, 21), L = Bit(w, 20);
    const unsigned op2 = Bits(w, 6, 5), rn = Bits(w, 19, 16), rt = Bits(w, 15, 12), rm = Bits(w, 3, 0);
    const bool unpriv = !P && Wb;
    const bool dual = !L && op2 >= 2; // LDRD (op2 10) / STRD (op2 11)
    if (dual && unpriv) return Unpred();
    if (!I && Bits(w, 11, 8) != 0) return Unpred();
    const char* name;
    unsigned size;
    bool sign = false, load;
    if (op2 == 1) { name = L ? (unpriv ? "ldrht" : "ldrh") : (unpriv ? "strht" : "strh"); size = 2; load = L; }
    else if (op2 == 2) { if (L) { name = unpriv ? "ldrsbt" : "ldrsb"; size = 1; sign = true; load = true; } else { name = "ldrd"; size = 8; load = true; } }
    else { if (L) { name = unpriv ? "ldrsht" : "ldrsh"; size = 2; sign = true; load = true; } else { name = "strd"; size = 8; load = false; } }
    const bool wback = !P || Wb;
    // UNPREDICTABLE forms (reported as undefined)
    if (rt == 15 && !dual) return Unpred();
    if (dual && (rt & 1 || rt == 14)) return Unpred();
    if (!I && rm == 15) return Unpred();
    if (wback && (rn == 15 || rn == rt || (dual && rn == rt + 1))) return Unpred();
    if (dual && !I && (rm == rt || rm == rt + 1) && load) return Unpred();
    if (unpriv && rn == 15) return Unpred();
    if (!exec) return Ok(name);
    const u32 off = I ? (Bits(w, 11, 8) << 4) | Bits(w, 3, 0) : R(rm);
    const u32 base = rn == 15 ? (pc + 8) & ~3u : R(rn);
    const u32 offaddr = U ? base + off : base - off;
    const u32 a = P ? offaddr : base;
    if (size == 8 && (a & 3)) return Fault(MemFault::Alignment, a, load ? Access::Read : Access::Write);
    if (load) {
        if (size == 8) {
            u32 v[2];
            if (const auto f = m.Read(a, v, 8); f != MemFault::None) return Fault(f, a, Access::Read);
            W(rt, v[0]);
            W(rt + 1, v[1]);
        } else {
            u32 v = 0;
            if (const auto f = m.Read(a, &v, size); f != MemFault::None) return Fault(f, a, Access::Read);
            if (sign) v = size == 1 ? static_cast<u32>(static_cast<i8>(v)) : static_cast<u32>(static_cast<i16>(v));
            W(rt, v);
        }
    } else {
        if (size == 8) {
            const u32 v[2] = {R(rt), R(rt + 1)};
            if (const auto f = m.Write(a, v, 8); f != MemFault::None) return Fault(f, a, Access::Write);
        } else {
            const u32 v = R(rt);
            if (const auto f = m.Write(a, &v, size); f != MemFault::None) return Fault(f, a, Access::Write);
        }
    }
    if (wback) W(rn, offaddr);
    return Ok(name);
}

// Load/store word and unsigned byte (A5.3): immediate (op1 010) and register (op1 011, bit 4 = 0).
HaltInfo A32Exec::LoadStore() {
    const bool reg = Bit(w, 25), P = Bit(w, 24), U = Bit(w, 23), B = Bit(w, 22), Wb = Bit(w, 21), L = Bit(w, 20);
    const unsigned rn = Bits(w, 19, 16), rt = Bits(w, 15, 12), rm = Bits(w, 3, 0);
    const bool unpriv = !P && Wb, wback = !P || Wb;
    static const char* const names[2][2][2] = {{{"str", "ldr"}, {"strb", "ldrb"}}, {{"strt", "ldrt"}, {"strbt", "ldrbt"}}};
    const char* name = names[unpriv][B][L];
    if (reg && rm == 15) return Unpred();
    if (wback && (rn == 15 || rn == rt)) return Unpred();
    if (B && rt == 15) return Unpred();
    if (unpriv && rt == 15 && L) return Unpred();
    if (!exec) return Ok(name);
    u32 off;
    if (reg) { bool c; off = ImmShiftC(R(rm), Bits(w, 6, 5), Bits(w, 11, 7), c); }
    else off = Bits(w, 11, 0);
    const u32 base = rn == 15 ? (pc + 8) & ~3u : R(rn);
    const u32 offaddr = U ? base + off : base - off;
    const u32 a = P ? offaddr : base;
    if (L) {
        u32 v = 0;
        if (const auto f = m.Read(a, &v, B ? 1 : 4); f != MemFault::None) return Fault(f, a, Access::Read);
        if (wback) W(rn, offaddr);
        if (rt == 15) {
            // LoadWritePC: interworking; an ARM-state target must be word aligned.
            if ((v & 3) == 2) return Unsup("LDR PC with an address that has bit 1 set (UNPREDICTABLE)");
            BXWritePC(v);
        } else {
            W(rt, v);
        }
    } else {
        const u32 v = rt == 15 ? pc + 8 : R(rt); // ARMv8: a stored PC is the instruction address + 8
        if (const auto f = m.Write(a, &v, B ? 1 : 4); f != MemFault::None) return Fault(f, a, Access::Write);
        if (wback) W(rn, offaddr);
    }
    return Ok(name);
}

// LDM/STM family (A5.5), including PUSH/POP. Forms with ^ (user registers, exception return) are
// privileged.
HaltInfo A32Exec::BlockTransfer() {
    const bool P = Bit(w, 24), U = Bit(w, 23), S = Bit(w, 22), Wb = Bit(w, 21), L = Bit(w, 20);
    const unsigned rn = Bits(w, 19, 16), list = Bits(w, 15, 0);
    if (S) return Unsup("LDM/STM with user registers or exception return (^)");
    if (rn == 15 || list == 0) return Unpred();
    const unsigned count = static_cast<unsigned>(__builtin_popcount(list));
    if (L && Wb && (list >> rn) & 1) return Unpred();  // writeback with Rn in the list (loads): UNPREDICTABLE
    if (!L && Wb && ((list >> rn) & 1) && (list & ((1u << rn) - 1))) return Unpred(); // Rn not lowest: UNPREDICTABLE
    static const char* const names[2][4] = {{"stmda", "stmia", "stmdb", "stmib"}, {"ldmda", "ldmia", "ldmdb", "ldmib"}};
    const char* name = names[L][(P << 1) | U];
    if (!exec) return Ok(name);
    const u32 base = R(rn);
    u32 start;
    if (U) start = P ? base + 4 : base;
    else start = P ? base - 4 * count : base - 4 * count + 4;
    const u32 end_wb = U ? base + 4 * count : base - 4 * count;
    if (start & 3) return Fault(MemFault::Alignment, start, L ? Access::Read : Access::Write);
    u32 vals[16];
    if (L) {
        if (const auto f = m.Read(start, vals, 4 * count); f != MemFault::None) return Fault(f, start, Access::Read);
        unsigned k = 0;
        u32 newpc = 0;
        bool loads_pc = false;
        for (unsigned r = 0; r < 16; ++r) {
            if (!((list >> r) & 1)) continue;
            if (r == 15) { newpc = vals[k++]; loads_pc = true; }
            else W(r, vals[k++]);
        }
        if (Wb) W(rn, end_wb);
        if (loads_pc) {
            if ((newpc & 3) == 2) return Unsup("LDM to PC with an address that has bit 1 set (UNPREDICTABLE)");
            BXWritePC(newpc);
        }
    } else {
        unsigned k = 0;
        for (unsigned r = 0; r < 16; ++r)
            if ((list >> r) & 1) vals[k++] = r == 15 ? pc + 8 : R(r);
        if (const auto f = m.Write(start, vals, 4 * count); f != MemFault::None) return Fault(f, start, Access::Write);
        if (Wb) W(rn, end_wb);
    }
    return Ok(name);
}

// B, BL (A5.5)
HaltInfo A32Exec::Branch() {
    const bool link = Bit(w, 24);
    if (!exec) return Ok(link ? "bl" : "b");
    const i32 off = static_cast<i32>(Bits(w, 23, 0) << 8) >> 6; // SignExtend(imm24:'00')
    if (link) W(14, pc + 4);
    BranchWritePC(pc + 8 + static_cast<u32>(off));
    return Ok(link ? "bl" : "b");
}

} // namespace nexus::cpu

namespace nexus::cpu {

namespace {
// Parallel add/subtract lane operation. kind: 1 S, 2 Q, 3 SH, 5 U, 6 UQ, 7 UH; op2: 0 ADD16 1 ASX
// 2 SAX 3 SUB16 4 ADD8 7 SUB8. Returns the result; ge receives the GE bits (S and U only).
u32 Parallel(unsigned kind, unsigned op2, u32 n, u32 m, u8& ge) {
    const bool sgn = kind < 4;
    const unsigned base = kind & 3; // 1 plain (GE), 2 saturating, 3 halving
    const bool bytes = op2 >= 4;
    const unsigned lanes = bytes ? 4 : 2, bits = bytes ? 8 : 16;
    auto lane = [&](u32 v, unsigned i) -> i64 {
        const u32 x = (v >> (i * bits)) & ((1u << bits) - 1);
        return sgn ? static_cast<i64>(bytes ? static_cast<i8>(x) : static_cast<i16>(x)) : static_cast<i64>(x);
    };
    u32 r = 0;
    ge = 0;
    for (unsigned i = 0; i < lanes; ++i) {
        i64 v;
        bool add;
        if (op2 == 1) { add = i == 1; v = add ? lane(n, 1) + lane(m, 0) : lane(n, 0) - lane(m, 1); }      // ASX
        else if (op2 == 2) { add = i == 0; v = add ? lane(n, 0) + lane(m, 1) : lane(n, 1) - lane(m, 0); } // SAX
        else { add = op2 == 0 || op2 == 4; v = add ? lane(n, i) + lane(m, i) : lane(n, i) - lane(m, i); }
        u32 out;
        if (base == 1) {
            const bool g = sgn ? v >= 0 : (add ? v >= (i64{1} << bits) : v >= 0);
            if (g) ge |= static_cast<u8>(bytes ? (1u << i) : (3u << (2 * i)));
            out = static_cast<u32>(v);
        } else if (base == 2) {
            const i64 hi = sgn ? (i64{1} << (bits - 1)) - 1 : (i64{1} << bits) - 1, lo = sgn ? -(i64{1} << (bits - 1)) : 0;
            out = static_cast<u32>(v > hi ? hi : v < lo ? lo : v);
        } else {
            out = static_cast<u32>(v >> 1);
        }
        r |= (out & ((1u << bits) - 1)) << (i * bits);
    }
    return r;
}
} // namespace

// Media instructions (A5.4)
HaltInfo A32Exec::Media() {
    const unsigned op1 = Bits(w, 24, 20), op2 = Bits(w, 7, 5);
    const unsigned rn = Bits(w, 3, 0), rm = Bits(w, 11, 8), rd16 = Bits(w, 19, 16);
    // ---- parallel add/subtract: cccc 0110 0kkk nnnn dddd 1111 ooo1 mmmm ----
    if ((op1 >> 3) == 0) {
        const unsigned kind = op1 & 7;
        static const char* const ops[8] = {"add16", "asx", "sax", "sub16", "add8", nullptr, nullptr, "sub8"};
        if (kind == 0 || kind == 4 || !ops[op2]) return Undef();
        const unsigned n = Bits(w, 19, 16), d = Bits(w, 15, 12), mm = Bits(w, 3, 0);
        if (Bits(w, 11, 8) != 15 || n == 15 || d == 15 || mm == 15) return Unpred();
        if (!exec) return Ok(ops[op2]);
        u8 ge;
        const u32 r = Parallel(kind, op2, R(n), R(mm), ge);
        W(d, r);
        if ((kind & 3) == 1) s.ge = ge;
        return Ok(ops[op2]);
    }
    // ---- packing, unpacking, saturation, reversal: cccc 0110 1xxx ----
    if ((op1 >> 3) == 1) {
        const unsigned o = op1 & 7, n = Bits(w, 19, 16), d = Bits(w, 15, 12), mm = Bits(w, 3, 0);
        // PKHBT / PKHTB
        if (o == 0 && (op2 & 1) == 0) {
            if (n == 15 || d == 15 || mm == 15) return Unpred();
            const bool tb = Bit(w, 6);
            if (!exec) return Ok(tb ? "pkhtb" : "pkhbt");
            bool c;
            const unsigned imm5 = Bits(w, 11, 7);
            const u32 sh = ImmShiftC(R(mm), tb ? 2 : 0, imm5, c);
            W(d, tb ? (R(n) & 0xFFFF0000u) | (sh & 0xFFFF) : (sh & 0xFFFF0000u) | (R(n) & 0xFFFF));
            return Ok(tb ? "pkhtb" : "pkhbt");
        }
        // SSAT / USAT (op1 0101x / 0111x, op2 xx0)
        if ((o == 2 || o == 3 || o == 6 || o == 7) && (op2 & 1) == 0) {
            const bool u = o >= 6;
            const unsigned sat = Bits(w, 20, 16);
            if (d == 15 || mm == 15) return Unpred();
            if (!exec) return Ok(u ? "usat" : "ssat");
            bool c, satd = false;
            const u32 opnd = ImmShiftC(R(mm), Bit(w, 6) ? 2 : 0, Bits(w, 11, 7), c);
            const i64 v = static_cast<i32>(opnd);
            W(d, u ? USat(v, sat, satd) : Sat(v, sat + 1, satd));
            if (satd) s.q = true;
            return Ok(u ? "usat" : "ssat");
        }
        if (op2 == 1 && (o == 2 || o == 6)) { // SSAT16 / USAT16
            const bool u = o == 6;
            const unsigned sat = Bits(w, 19, 16);
            if (Bits(w, 11, 8) != 15 || d == 15 || mm == 15) return Unpred();
            if (!exec) return Ok(u ? "usat16" : "ssat16");
            bool satd = false;
            const u32 v = R(mm);
            const i64 lo = static_cast<i16>(v), hi = static_cast<i16>(v >> 16);
            const u32 rl = u ? USat(lo, sat, satd) : Sat(lo, sat + 1, satd);
            const u32 rh = u ? USat(hi, sat, satd) : Sat(hi, sat + 1, satd);
            W(d, (rl & 0xFFFF) | (rh << 16));
            if (satd) s.q = true;
            return Ok(u ? "usat16" : "ssat16");
        }
        if (op2 == 3) { // extend (and add): o 0 SXTAB16, 2 SXTAB, 3 SXTAH, 4 UXTAB16, 6 UXTAB, 7 UXTAH
            static const char* const ext[8] = {"sxtab16", nullptr, "sxtab", "sxtah", "uxtab16", nullptr, "uxtab", "uxtah"};
            static const char* const ext0[8] = {"sxtb16", nullptr, "sxtb", "sxth", "uxtb16", nullptr, "uxtb", "uxth"};
            if (!ext[o] || Bits(w, 9, 8) != 0 || d == 15 || mm == 15) return Unpred();
            const char* name = n == 15 ? ext0[o] : ext[o];
            if (!exec) return Ok(name);
            const u32 v = Ror32(R(mm), 8 * Bits(w, 11, 10));
            const u32 acc = n == 15 ? 0 : R(n);
            u32 r;
            switch (o) {
            case 0: r = ((acc + static_cast<u32>(static_cast<i8>(v))) & 0xFFFF) | (((acc >> 16) + static_cast<u32>(static_cast<i8>(v >> 16))) << 16); break;
            case 4: r = ((acc + (v & 0xFF)) & 0xFFFF) | (((acc >> 16) + ((v >> 16) & 0xFF)) << 16); break;
            case 2: r = acc + static_cast<u32>(static_cast<i8>(v)); break;
            case 3: r = acc + static_cast<u32>(static_cast<i16>(v)); break;
            case 6: r = acc + (v & 0xFF); break;
            default: r = acc + (v & 0xFFFF); break;
            }
            W(d, r);
            return Ok(name);
        }
        if (o == 0 && op2 == 5) { // SEL
            if (Bits(w, 11, 8) != 15 || n == 15 || d == 15 || mm == 15) return Unpred();
            if (!exec) return Ok("sel");
            u32 r = 0;
            for (unsigned i = 0; i < 4; ++i) r |= (((s.ge >> i) & 1) ? R(n) : R(mm)) & (0xFFu << (8 * i));
            W(d, r);
            return Ok("sel");
        }
        if ((o == 3 || o == 7) && (op2 == 1 || op2 == 5)) { // REV REV16 RBIT REVSH
            static const char* const nm[2][2] = {{"rev", "rev16"}, {"rbit", "revsh"}};
            const char* name = nm[o == 7][op2 == 5];
            if (Bits(w, 19, 16) != 15 || Bits(w, 11, 8) != 15 || d == 15 || mm == 15) return Unpred();
            if (!exec) return Ok(name);
            const u32 v = R(mm);
            u32 r;
            if (o == 3 && op2 == 1) r = __builtin_bswap32(v);
            else if (o == 3) r = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
            else if (op2 == 1) { r = 0; for (int i = 0; i < 32; ++i) r |= ((v >> i) & 1) << (31 - i); }
            else r = static_cast<u32>(static_cast<i16>(((v & 0xFF) << 8) | ((v >> 8) & 0xFF)));
            W(d, r);
            return Ok(name);
        }
        return Undef();
    }
    // ---- signed multiplies and divide: cccc 0111 0xxx ----
    if ((op1 >> 3) == 2) {
        const unsigned o = op1 & 7, ra = Bits(w, 15, 12);
        const bool M = Bit(w, 5);
        if (rd16 == 15 || rn == 15 || rm == 15) return Unpred();
        if ((o == 1 || o == 3) && op2 == 0) { // SDIV / UDIV
            if (ra != 15) return Unpred();
            const bool u = o == 3;
            if (!exec) return Ok(u ? "udiv" : "sdiv");
            const u32 a = R(rn), b = R(rm);
            u32 r;
            if (b == 0) r = 0; // ARMv8 AArch32: no divide-by-zero trap, result 0
            else if (u) r = a / b;
            else if (a == 0x80000000u && b == 0xFFFFFFFFu) r = 0x80000000u;
            else r = static_cast<u32>(static_cast<i32>(a) / static_cast<i32>(b));
            W(rd16, r);
            return Ok(u ? "udiv" : "sdiv");
        }
        auto lo = [](u32 v) { return static_cast<i64>(static_cast<i16>(v)); };
        auto hi = [](u32 v) { return static_cast<i64>(static_cast<i16>(v >> 16)); };
        if (o == 0 && op2 < 4) { // SMLAD SMUAD (op2 00x), SMLSD SMUSD (01x)
            const bool sub = op2 >= 2, acc = ra != 15;
            static const char* const nm[2][2] = {{"smuad", "smlad"}, {"smusd", "smlsd"}};
            const char* name = nm[sub][acc];
            if (!exec) return Ok(name);
            const u32 b = M ? Ror32(R(rm), 16) : R(rm);
            const i64 p1 = lo(R(rn)) * lo(b), p2 = hi(R(rn)) * hi(b);
            const i64 r = (sub ? p1 - p2 : p1 + p2) + (acc ? static_cast<i32>(R(ra)) : 0);
            W(rd16, static_cast<u32>(r));
            if (r != static_cast<i32>(r)) s.q = true;
            return Ok(name);
        }
        if (o == 4 && op2 < 4) { // SMLALD (00x), SMLSLD (01x): RdLo = Ra field, RdHi = Rd field
            const bool sub = op2 >= 2;
            if (ra == 15 || ra == rd16) return Unpred();
            if (!exec) return Ok(sub ? "smlsld" : "smlald");
            const u32 b = M ? Ror32(R(rm), 16) : R(rm);
            const i64 p1 = lo(R(rn)) * lo(b), p2 = hi(R(rn)) * hi(b);
            const u64 accv = (u64{R(rd16)} << 32) | R(ra);
            const u64 r = accv + static_cast<u64>(sub ? p1 - p2 : p1 + p2);
            W(ra, static_cast<u32>(r));
            W(rd16, static_cast<u32>(r >> 32));
            return Ok(sub ? "smlsld" : "smlald");
        }
        if (o == 5 && (op2 < 2 || op2 >= 6)) { // SMMLA/SMMUL (00x), SMMLS (11x); bit 5 = round
            const bool sub = op2 >= 6, acc = ra != 15;
            if (sub && !acc) return Unpred();
            const char* name = sub ? "smmls" : (acc ? "smmla" : "smmul");
            if (!exec) return Ok(name);
            const i64 prod = static_cast<i64>(static_cast<i32>(R(rn))) * static_cast<i32>(R(rm));
            i64 r = acc ? static_cast<i64>(static_cast<u64>(R(ra)) << 32) : 0;
            r = sub ? static_cast<i64>(static_cast<u64>(r) - static_cast<u64>(prod)) : static_cast<i64>(static_cast<u64>(r) + static_cast<u64>(prod));
            if (M) r = static_cast<i64>(static_cast<u64>(r) + 0x80000000u);
            W(rd16, static_cast<u32>(static_cast<u64>(r) >> 32));
            return Ok(name);
        }
        return Undef();
    }
    // ---- 11xxx ----
    if (op1 == 0x18 && op2 == 0) { // USAD8 / USADA8
        const unsigned ra = Bits(w, 15, 12);
        if (rd16 == 15 || rn == 15 || rm == 15) return Unpred();
        const char* name = ra == 15 ? "usad8" : "usada8";
        if (!exec) return Ok(name);
        u32 sum = ra == 15 ? 0 : R(ra);
        for (unsigned i = 0; i < 4; ++i) {
            const int a = (R(rn) >> (8 * i)) & 0xFF, b = (R(rm) >> (8 * i)) & 0xFF;
            sum += static_cast<u32>(a > b ? a - b : b - a);
        }
        W(rd16, sum);
        return Ok(name);
    }
    if ((op1 & 0x1E) == 0x1A && (op2 & 3) == 2) { // SBFX
        const unsigned lsb = Bits(w, 11, 7), wm1 = Bits(w, 20, 16), d = Bits(w, 15, 12), n = Bits(w, 3, 0);
        if (d == 15 || n == 15 || lsb + wm1 > 31) return Unpred();
        if (!exec) return Ok("sbfx");
        const u32 v = R(n) << (31 - (lsb + wm1));
        W(d, static_cast<u32>(static_cast<i32>(v) >> (31 - wm1)));
        return Ok("sbfx");
    }
    if ((op1 & 0x1E) == 0x1E && (op2 & 3) == 2) { // UBFX
        const unsigned lsb = Bits(w, 11, 7), wm1 = Bits(w, 20, 16), d = Bits(w, 15, 12), n = Bits(w, 3, 0);
        if (d == 15 || n == 15 || lsb + wm1 > 31) return Unpred();
        if (!exec) return Ok("ubfx");
        const u32 v = R(n) >> lsb;
        W(d, wm1 == 31 ? v : v & ((1u << (wm1 + 1)) - 1));
        return Ok("ubfx");
    }
    if ((op1 & 0x1E) == 0x1C && (op2 & 3) == 0) { // BFC (Rn = 1111) / BFI
        const unsigned lsb = Bits(w, 11, 7), msb = Bits(w, 20, 16), d = Bits(w, 15, 12), n = Bits(w, 3, 0);
        if (d == 15 || msb < lsb) return Unpred();
        const char* name = n == 15 ? "bfc" : "bfi";
        if (!exec) return Ok(name);
        const u32 width = msb - lsb + 1;
        const u32 mask = (width == 32 ? ~0u : ((1u << width) - 1)) << lsb;
        const u32 src = n == 15 ? 0 : R(n) << lsb;
        W(d, (R(d) & ~mask) | (src & mask));
        return Ok(name);
    }
    if (op1 == 0x1F && op2 == 7) { // UDF: permanently undefined
        return Undef();
    }
    return Undef();
}

// Coprocessor space and SVC (A5.6). VFP and Advanced SIMD (coprocessors 10, 11) are not implemented
// yet; of CP15, the EL0-accessible thread ID registers and the generic timer counter are.
HaltInfo A32Exec::Coproc() {
    if (Bits(w, 27, 24) == 15) { // SVC
        if (!exec) return Ok("svc");
        HaltInfo h;
        h.reason = Halt::Svc;
        h.word = w;
        h.imm = Bits(w, 23, 0);
        h.what = "svc";
        return h;
    }
    const unsigned cp = Bits(w, 11, 8);
    if ((cp & 0xE) == 0xA) return Unsup("VFP / Advanced SIMD (AArch32) not implemented yet");
    if (cp == 15) {
        const unsigned rt = Bits(w, 15, 12);
        if (Bits(w, 27, 24) == 14 && Bit(w, 4)) { // MRC / MCR
            const bool L = Bit(w, 20);
            const unsigned opc1 = Bits(w, 23, 21), crn = Bits(w, 19, 16), opc2 = Bits(w, 7, 5), crm = Bits(w, 3, 0);
            if (crn == 13 && opc1 == 0 && crm == 0 && (opc2 == 2 || opc2 == 3)) { // TPIDRURW / TPIDRURO
                if (rt == 15) return Unpred();
                if (!L && opc2 == 3) return Undef(); // TPIDRURO is read-only at EL0
                const char* name = L ? "mrc" : "mcr";
                if (!exec) return Ok(name);
                u64& reg = opc2 == 2 ? s.tpidr_el0 : s.tpidrro_el0;
                if (L) W(rt, static_cast<u32>(reg));
                else reg = (reg & ~u64{0xFFFFFFFF}) | R(rt);
                return Ok(name);
            }
            if (L && crn == 14 && opc1 == 0 && crm == 0 && opc2 == 0) { // CNTFRQ
                if (rt == 15) return Unpred();
                if (!exec) return Ok("mrc");
                W(rt, static_cast<u32>(s.cntfrq_el0));
                return Ok("mrc");
            }
            return Unsup("CP15 register access not available or not implemented at EL0");
        }
        if (Bits(w, 27, 21) == 0x62) { // MRRC / MCRR (1100 010L)
            const bool L = Bit(w, 20);
            const unsigned rt2 = Bits(w, 19, 16), opc1 = Bits(w, 7, 4), crm = Bits(w, 3, 0);
            if (L && opc1 == 1 && crm == 14) { // CNTVCT
                if (rt == 15 || rt2 == 15 || rt == rt2) return Unpred();
                if (!exec) return Ok("mrrc");
                const u64 v = I.read_counter ? I.read_counter() : s.cntvct_el0;
                W(rt, static_cast<u32>(v));
                W(rt2, static_cast<u32>(v >> 32));
                return Ok("mrrc");
            }
            return Unsup("CP15 64-bit register access not available or not implemented at EL0");
        }
        return Unsup("CP15 LDC/STC/CDP");
    }
    if (cp == 14) return Unsup("CP14 (debug and trace registers)");
    return Undef(); // coprocessors other than 10, 11, 14, 15 do not exist in ARMv8
}

// cond == 1111 (A5.7)
HaltInfo A32Exec::Unconditional() {
    if (P(w, "1111 0001 0000 xxx0 xxxx xxxx xx0x xxxx")) { // CPS / SETEND
        if (Bit(w, 16)) { // SETEND
            if (Bits(w, 15, 10) || Bits(w, 8, 0) || Bits(w, 19, 17)) return Unpred();
            if (Bit(w, 9)) return Unsup("SETEND BE (big-endian data accesses)");
            return Ok("setend");
        }
        return Unsup("CPS");
    }
    if (P(w, "1111 0101 0111 1111 1111 0000 xxxx xxxx")) { // barriers, CLREX
        const unsigned op = Bits(w, 7, 4);
        if (op == 1) { if (Bits(w, 3, 0) != 15) return Unpred(); if (exec) s.excl_valid = false; return Ok("clrex"); }
        if (op == 4) return Ok("dsb");
        if (op == 5) return Ok("dmb");
        if (op == 6) return Ok("isb");
        return Undef();
    }
    if (P(w, "1111 0100 x101 xxxx 1111 xxxx xxxx xxxx")) return Ok("pli");           // PLI (immediate)
    if (P(w, "1111 0101 xx01 xxxx 1111 xxxx xxxx xxxx")) {                            // PLD/PLDW (immediate, literal)
        if (!Bit(w, 22) && Bits(w, 19, 16) == 15) return Unpred();                    // literal form: R is (1)
        return Ok(Bit(w, 22) ? "pld" : "pldw");
    }
    if (P(w, "1111 0110 x101 xxxx 1111 xxxx xxx0 xxxx")) return Bits(w, 3, 0) == 15 ? Unpred() : Ok("pli");   // PLI (register)
    if (P(w, "1111 0111 xx01 xxxx 1111 xxxx xxx0 xxxx")) return Bits(w, 3, 0) == 15 ? Unpred() : Ok(Bit(w, 22) ? "pld" : "pldw");
    if (P(w, "1111 101x xxxx xxxx xxxx xxxx xxxx xxxx")) { // BLX (immediate): switches to Thumb
        if (!exec) return Ok("blx");
        const i32 off = static_cast<i32>(Bits(w, 23, 0) << 8) >> 6;
        W(14, pc + 4);
        s.thumb = true;
        next = (pc + 8 + static_cast<u32>(off) + (Bit(w, 24) << 1));
        return Ok("blx");
    }
    if (P(w, "1111 100x x1x0 xxxx xxxx xxxx xxxx xxxx") || P(w, "1111 100x x0x1 xxxx xxxx xxxx xxxx xxxx")) return Unsup("SRS/RFE");
    if (P(w, "1111 001x xxxx xxxx xxxx xxxx xxxx xxxx") || P(w, "1111 0100 xxx0 xxxx xxxx xxxx xxxx xxxx"))
        return Unsup("Advanced SIMD (AArch32) not implemented yet");
    if (P(w, "1111 1110 xxxx xxxx xxxx 101x xxxx xxxx") || P(w, "1111 1100 1x11 xxxx xxxx 101x xxxx xxxx"))
        return Unsup("VFP (ARMv8 unconditional forms) not implemented yet");
    return Undef();
}

HaltInfo A32Exec::Exec() {
    const u32 cond = Bits(w, 31, 28);
    if (cond == 15) return Unconditional();
    const unsigned op1 = Bits(w, 27, 25);
    const unsigned dop1 = Bits(w, 24, 20), dop2 = Bits(w, 7, 4);
    switch (op1) {
    case 0: case 1: {
        if (op1 == 1) {
            if (P(dop1 << 27, "10xx0")) {
                if (dop1 == 0x10 || dop1 == 0x14) { // MOVW / MOVT
                    const unsigned rd = Bits(w, 15, 12);
                    if (rd == 15) return Unpred();
                    const bool t = dop1 == 0x14;
                    if (!exec) return Ok(t ? "movt" : "movw");
                    const u32 imm = (Bits(w, 19, 16) << 12) | Bits(w, 11, 0);
                    W(rd, t ? (R(rd) & 0xFFFF) | (imm << 16) : imm);
                    return Ok(t ? "movt" : "movw");
                }
                // MSR (immediate) and hints: cccc 0011 0R10 mmmm 1111 iiii iiii iiii
                if (Bits(w, 15, 12) != 15) return Unpred();
                const unsigned mask = Bits(w, 19, 16);
                if (!Bit(w, 22) && mask == 0) { // hints: NOP YIELD WFE WFI SEV SEVL CSDB, DBG, reserved hints are NOPs
                    if (Bits(w, 11, 8) != 0) return Unpred();
                    return Ok("hint");
                }
                if (Bit(w, 22)) return Unsup("MSR SPSR (immediate)");
                if (mask & 3) return Unsup("MSR CPSR (immediate, system level)");
                if (!exec) return Ok("msr");
                bool c;
                const u32 v = ExpandImmC(Bits(w, 11, 0), c);
                if (mask & 8) { s.n = v >> 31; s.z = (v >> 30) & 1; s.c = (v >> 29) & 1; s.v = (v >> 28) & 1; s.q = (v >> 27) & 1; }
                if (mask & 4) s.ge = (v >> 16) & 15;
                return Ok("msr");
            }
            return DataProcImm();
        }
        const bool misc_op1 = (dop1 & 0x19) == 0x10; // 10xx0
        if (!misc_op1 && !(dop2 & 1)) return DataProc();
        if (!misc_op1 && (dop2 & 9) == 1) return DataProc(); // register-shifted register (op2 0xx1)
        if (misc_op1 && !(dop2 & 8)) return Misc();
        if (misc_op1 && (dop2 & 9) == 8) return HalfMul();
        if (dop2 == 9) return (dop1 & 0x10) ? Sync() : Multiply();
        if (dop2 == 11 || (dop2 & 0xD) == 0xD) return ExtraLoadStore();
        return Undef();
    }
    case 2: return LoadStore();
    case 3: return Bit(w, 4) ? Media() : LoadStore();
    case 4: return BlockTransfer();
    case 5: return Branch();
    default: return Coproc();
    }
}

HaltInfo A32Interpreter::ExecArm(u32 w) {
    A32Exec e(*this, w);
    const u32 cond = w >> 28;
    if (exec_ && cond != 15 && !e.CondPassed(cond)) {
        // A failed condition makes the instruction a NOP, but an invalid encoding stays invalid.
        exec_ = false;
        A32Exec v(*this, w);
        HaltInfo h = v.Exec();
        exec_ = true;
        if (h.reason == Halt::None || h.reason == Halt::Svc || h.reason == Halt::Brk) {
            s_.pc = e.next;
            HaltInfo ok;
            ok.what = h.what;
            return ok;
        }
        return h;
    }
    HaltInfo h = e.Exec();
    if (exec_ && (h.reason == Halt::None || h.reason == Halt::Svc)) s_.pc = e.next;
    return h;
}

HaltInfo A32Interpreter::Step() {
    if (s_.thumb) {
        HaltInfo h;
        h.reason = Halt::Unsupported;
        h.what = "Thumb (T32) execution not implemented yet";
        return h;
    }
    u32 word = 0;
    const u32 pc = static_cast<u32>(s_.pc);
    if (const auto f = mem_.ReadValue(pc, word, Access::Execute); f != MemFault::None) {
        HaltInfo h;
        h.reason = Halt::MemoryFault;
        h.addr = pc;
        h.fault = f;
        h.access = Access::Execute;
        h.what = "instruction fetch";
        return h;
    }
    HaltInfo h = ExecArm(word);
    if (h.reason == Halt::None || h.reason == Halt::Svc) ++count_;
    return h;
}

HaltInfo A32Interpreter::Run(u64 max_steps) {
    for (u64 n = 0; n < max_steps; ++n) {
        HaltInfo h = Step();
        if (h.reason != Halt::None) return h;
    }
    HaltInfo h;
    h.reason = Halt::StepLimit;
    return h;
}

HaltInfo A32Interpreter::ClassifyArm(u32 word) {
    static FlatMemory dummy(0, 0x1000);
    A32Interpreter in(dummy);
    in.exec_ = false;
    A32Exec e(in, word);
    return e.Exec();
}

} // namespace nexus::cpu
