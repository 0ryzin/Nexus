// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS AArch32 reference interpreter: T32 (Thumb and Thumb-2) instructions. Original NEXUS code
// written from the Arm ARM T32 encoding tables (A6.2, A6.3) and instruction pseudocode.
//
// T32 has its own validity rules (SP and PC are UNPREDICTABLE in most operand positions), its own
// immediates (ThumbExpandImm) and IT blocks; those are handled here. Register-only operations whose
// semantics are identical to an A32 instruction (multiplies, saturation, parallel arithmetic,
// extension, reversal, bitfields, CRC32) are re-encoded as that A32 instruction and run by the
// already-tested A32 handler (Sub()).
#include "cpu/a32_exec.h"

namespace nexus::cpu {

namespace {
// ThumbExpandImm_C
u32 ThumbExpandImmC(u32 imm12, bool cin, bool& cout, bool& unpred) {
    unpred = false;
    if ((imm12 >> 10) == 0) {
        const u32 b = imm12 & 0xFF;
        cout = cin;
        switch ((imm12 >> 8) & 3) {
        case 0: return b;
        case 1: if (!b) unpred = true; return (b << 16) | b;
        case 2: if (!b) unpred = true; return (b << 24) | (b << 8);
        default: if (!b) unpred = true; return (b << 24) | (b << 16) | (b << 8) | b;
        }
    }
    const u32 unrot = 0x80 | (imm12 & 0x7F);
    const u32 r = Ror32(unrot, (imm12 >> 7) & 31);
    cout = r >> 31;
    return r;
}
} // namespace

HaltInfo A32Exec::Sub(u32 a32word, HaltInfo (A32Exec::*fn)()) {
    A32Exec e(I, (a32word & 0x0FFFFFFF) | 0xE0000000u, 4);
    HaltInfo h = (e.*fn)();
    h.word = w; // the instruction as it is in memory
    return h;
}

HaltInfo A32Exec::SubRaw(u32 a32word, HaltInfo (A32Exec::*fn)()) {
    A32Exec e(I, a32word, 4);
    HaltInfo h = (e.*fn)();
    h.word = w;
    return h;
}

HaltInfo A32Exec::LoadWritePC(u32 v) {
    if (!BXWritePC(v)) return Unsup("load to PC of an ARM address with bit 1 set (UNPREDICTABLE)");
    return Ok("ldr");
}

// ---------------------------------------------------------------- 16-bit ----------------------
HaltInfo A32Exec::Thumb16() {
    const u32 h = w & 0xFFFF;
    const bool setflags = !InIT();
    // Shift (immediate), add, subtract, move, compare (A6.2.1)
    if ((h >> 14) == 0) {
        const unsigned opc = (h >> 9) & 0x1F;
        if (opc < 0xC) { // LSL/LSR/ASR #imm; LSL #0 is MOVS Rd, Rm
            const unsigned type = (h >> 11) & 3, imm5 = (h >> 6) & 31, rm = (h >> 3) & 7, rd = h & 7;
            if (type == 0 && imm5 == 0 && InIT()) return Unpred(); // MOVS (register) T2 inside IT
            bool c;
            const u32 sh = exec ? ImmShiftC(R(rm), type, imm5, c) : 0;
            if (!exec) return Ok(type == 0 ? (imm5 ? "lsls" : "movs") : type == 1 ? "lsrs" : "asrs");
            return DoDp(*this, 13, setflags, 0, rd, sh, c, false);
        }
        const unsigned rd = h & 7, rn = (h >> 3) & 7;
        switch (opc) {
        case 0xC: return DoDp(*this, 4, setflags, rn, rd, exec ? R((h >> 6) & 7) : 0, s.c, false);  // ADD (register)
        case 0xD: return DoDp(*this, 2, setflags, rn, rd, exec ? R((h >> 6) & 7) : 0, s.c, false);  // SUB (register)
        case 0xE: return DoDp(*this, 4, setflags, rn, rd, (h >> 6) & 7, s.c, false);                // ADD (imm3)
        case 0xF: return DoDp(*this, 2, setflags, rn, rd, (h >> 6) & 7, s.c, false);                // SUB (imm3)
        default: {
            const unsigned r8 = (h >> 8) & 7, imm8 = h & 0xFF;
            switch (opc >> 2) {
            case 4: return DoDp(*this, 13, setflags, 0, r8, imm8, s.c, false); // MOV (immediate)
            case 5: return DoDp(*this, 10, true, r8, 0, imm8, s.c, false);     // CMP (immediate)
            case 6: return DoDp(*this, 4, setflags, r8, r8, imm8, s.c, false); // ADD (immediate, T2)
            default: return DoDp(*this, 2, setflags, r8, r8, imm8, s.c, false);// SUB (immediate, T2)
            }
        }
        }
    }
    // Data-processing (A6.2.2)
    if ((h >> 10) == 0x10) {
        const unsigned op = (h >> 6) & 15, rm = (h >> 3) & 7, rdn = h & 7;
        bool c;
        switch (op) {
        case 2: case 3: case 4: case 7: { // LSL LSR ASR ROR (register)
            static const unsigned type[8] = {0, 0, 0, 1, 2, 0, 0, 3};
            if (!exec) return Ok("shift");
            const u32 sh = ShiftC(R(rdn), type[op], R(rm) & 0xFF, s.c, c);
            return DoDp(*this, 13, setflags, 0, rdn, sh, c, false);
        }
        case 9: return DoDp(*this, 3, setflags, rm, rdn, 0, s.c, false); // RSB #0 (NEG)
        case 13: // MUL Rdm, Rn, Rdm
            if (!exec) return Ok("muls");
            W(rdn, R(rdn) * R(rm));
            if (setflags) SetNZ(R(rdn));
            return Ok("muls");
        default: {
            static const int dp[16] = {0, 1, -1, -1, -1, 5, 6, -1, 8, -1, 10, 11, 12, -1, 14, 15};
            const unsigned o = static_cast<unsigned>(dp[op]);
            const bool test = o >= 8 && o <= 11;
            return DoDp(*this, o, test ? true : setflags, test ? rdn : (o == 15 ? 0 : rdn), test ? 0 : rdn, exec ? R(rm) : 0, s.c, false);
        }
        }
    }
    // Special data processing and branch and exchange (A6.2.3)
    if ((h >> 10) == 0x11) {
        const unsigned op = (h >> 8) & 3, rm = (h >> 3) & 15, rdn = ((h >> 4) & 8) | (h & 7);
        switch (op) {
        case 0: // ADD (register) T2, no flags
            if (rdn == 15 && rm == 15) return Unpred();
            if (rdn == 15 && InIT() && !LastInIT()) return Unpred();
            return DoDp(*this, 4, false, rdn, rdn, exec ? R(rm) : 0, s.c, false);
        case 1: // CMP (register) T2
            if ((rdn < 8 && rm < 8) || rdn == 15 || rm == 15) return Unpred();
            return DoDp(*this, 10, true, rdn, 0, exec ? R(rm) : 0, s.c, false);
        case 2: // MOV (register) T1, no flags
            if (rdn == 15 && InIT() && !LastInIT()) return Unpred();
            return DoDp(*this, 13, false, 0, rdn, exec ? R(rm) : 0, s.c, false);
        default: { // BX / BLX (register)
            const bool link = (h >> 7) & 1;
            if (h & 7) return Unpred();
            if (InIT() && !LastInIT()) return Unpred();
            if (link && rm == 15) return Unpred();
            if (!exec) return Ok(link ? "blx" : "bx");
            const u32 target = R(rm);
            if (link) W(14, (pc + 2) | 1);
            if (!BXWritePC(target)) return Unsup("BX to an ARM address with bit 1 set (UNPREDICTABLE)");
            return Ok(link ? "blx" : "bx");
        }
        }
    }
    // LDR (literal)
    if ((h >> 11) == 0x09) {
        const unsigned rt = (h >> 8) & 7;
        if (!exec) return Ok("ldr");
        const u32 a = ((pc + 4) & ~3u) + ((h & 0xFF) << 2);
        u32 v;
        if (const auto f = m.Read(a, &v, 4); f != MemFault::None) return Fault(f, a, Access::Read);
        W(rt, v);
        return Ok("ldr");
    }
    // Load/store single data item (A6.2.4)
    if ((h >> 12) == 5 || (h >> 13) == 3 || (h >> 13) == 4) {
        unsigned size, rt = h & 7, rn = (h >> 3) & 7;
        bool load, sign = false;
        u32 a = 0;
        const char* name;
        if ((h >> 12) == 5) { // register offset
            static const char* const nm[8] = {"str", "strh", "strb", "ldrsb", "ldr", "ldrh", "ldrb", "ldrsh"};
            static const unsigned sz[8] = {4, 2, 1, 1, 4, 2, 1, 2};
            const unsigned op = (h >> 9) & 7;
            name = nm[op]; size = sz[op]; load = op >= 3; sign = op == 3 || op == 7;
            if (exec) a = R(rn) + R((h >> 6) & 7);
        } else if ((h >> 13) == 3) { // word/byte immediate
            const bool byte = (h >> 12) & 1;
            load = (h >> 11) & 1; size = byte ? 1 : 4;
            name = load ? (byte ? "ldrb" : "ldr") : (byte ? "strb" : "str");
            if (exec) a = R(rn) + (((h >> 6) & 31) << (byte ? 0 : 2));
        } else if ((h >> 12) == 8) { // halfword immediate
            load = (h >> 11) & 1; size = 2;
            name = load ? "ldrh" : "strh";
            if (exec) a = R(rn) + (((h >> 6) & 31) << 1);
        } else { // SP-relative
            load = (h >> 11) & 1; size = 4; rt = (h >> 8) & 7;
            name = load ? "ldr" : "str";
            if (exec) a = R(13) + ((h & 0xFF) << 2);
        }
        if (!exec) return Ok(name);
        if (load) {
            u32 v = 0;
            if (const auto f = m.Read(a, &v, size); f != MemFault::None) return Fault(f, a, Access::Read);
            if (sign) v = size == 1 ? static_cast<u32>(static_cast<i8>(v)) : static_cast<u32>(static_cast<i16>(v));
            W(rt, v);
        } else {
            const u32 v = R(rt);
            if (const auto f = m.Write(a, &v, size); f != MemFault::None) return Fault(f, a, Access::Write);
        }
        return Ok(name);
    }
    // ADR, ADD (SP plus immediate)
    if ((h >> 11) == 0x14 || (h >> 11) == 0x15) {
        const unsigned rd = (h >> 8) & 7;
        const bool sp = (h >> 11) == 0x15;
        if (!exec) return Ok(sp ? "add" : "adr");
        W(rd, (sp ? R(13) : (pc + 4) & ~3u) + ((h & 0xFF) << 2));
        return Ok(sp ? "add" : "adr");
    }
    // Miscellaneous 16-bit (A6.2.5)
    if ((h >> 12) == 0xB) {
        if ((h >> 8) == 0xB0) { // ADD/SUB SP, SP, #imm7*4
            if (!exec) return Ok("add");
            const u32 imm = (h & 0x7F) << 2;
            W(13, (h & 0x80) ? R(13) - imm : R(13) + imm);
            return Ok((h & 0x80) ? "sub" : "add");
        }
        if ((h & 0x0500) == 0x0100) { // CBZ / CBNZ
            if (InIT()) return Unpred();
            const bool nz = (h >> 11) & 1;
            if (!exec) return Ok(nz ? "cbnz" : "cbz");
            const u32 imm = (((h >> 9) & 1) << 6) | (((h >> 3) & 31) << 1);
            if ((R(h & 7) == 0) != nz) BranchWritePC(pc + 4 + imm);
            return Ok(nz ? "cbnz" : "cbz");
        }
        if ((h >> 8) == 0xB2) { // SXTH SXTB UXTH UXTB
            static const char* const nm[4] = {"sxth", "sxtb", "uxth", "uxtb"};
            const unsigned op = (h >> 6) & 3;
            if (!exec) return Ok(nm[op]);
            const u32 v = R((h >> 3) & 7);
            const u32 r = op == 0 ? static_cast<u32>(static_cast<i16>(v)) : op == 1 ? static_cast<u32>(static_cast<i8>(v)) : op == 2 ? (v & 0xFFFF) : (v & 0xFF);
            W(h & 7, r);
            return Ok(nm[op]);
        }
        if ((h >> 9) == 0x5A || (h >> 9) == 0x5E) { // PUSH / POP
            const bool pop = (h >> 11) & 1;
            const u32 list = (h & 0xFF) | (((h >> 8) & 1) << (pop ? 15 : 14));
            if (list == 0) return Unpred();
            if (pop && ((list >> 15) & 1) && InIT() && !LastInIT()) return Unpred();
            if (!exec) return Ok(pop ? "pop" : "push");
            const unsigned n = static_cast<unsigned>(__builtin_popcount(list));
            u32 vals[16];
            if (pop) {
                const u32 a = R(13);
                if (a & 3) return Fault(MemFault::Alignment, a, Access::Read); // LDM/STM need word alignment
                if (const auto f = m.Read(a, vals, 4 * n); f != MemFault::None) return Fault(f, a, Access::Read);
                unsigned k = 0;
                u32 newpc = 0;
                for (unsigned r = 0; r < 16; ++r)
                    if ((list >> r) & 1) { if (r == 15) newpc = vals[k++]; else W(r, vals[k++]); }
                W(13, a + 4 * n);
                if ((list >> 15) & 1) return LoadWritePC(newpc);
            } else {
                const u32 a = R(13) - 4 * n;
                unsigned k = 0;
                for (unsigned r = 0; r < 15; ++r)
                    if ((list >> r) & 1) vals[k++] = R(r);
                if (a & 3) return Fault(MemFault::Alignment, a, Access::Write); // LDM/STM need word alignment
                if (const auto f = m.Write(a, vals, 4 * n); f != MemFault::None) return Fault(f, a, Access::Write);
                W(13, a);
            }
            return Ok(pop ? "pop" : "push");
        }
        if ((h & 0xFFE0) == 0xB640) { // SETEND: 1011 0110 010(1) E (0)(0)(0)
            if (InIT() || !((h >> 4) & 1) || (h & 7)) return Unpred();
            if ((h >> 3) & 1) return Unsup("SETEND BE (big-endian data accesses)");
            return Ok("setend");
        }
        if ((h & 0xFFE0) == 0xB660) return Unsup("CPS");
        if ((h >> 8) == 0xBA) { // REV REV16 HLT REVSH
            const unsigned op = (h >> 6) & 3;
            if (op == 2) return Unsup("HLT (halting debug)");
            static const char* const nm[4] = {"rev", "rev16", "hlt", "revsh"};
            if (!exec) return Ok(nm[op]);
            const u32 v = R((h >> 3) & 7);
            u32 r;
            if (op == 0) r = __builtin_bswap32(v);
            else if (op == 1) r = ((v & 0x00FF00FFu) << 8) | ((v >> 8) & 0x00FF00FFu);
            else r = static_cast<u32>(static_cast<i16>(((v & 0xFF) << 8) | ((v >> 8) & 0xFF)));
            W(h & 7, r);
            return Ok(nm[op]);
        }
        if ((h >> 8) == 0xBE) { // BKPT
            if (!exec) return Ok("bkpt");
            HaltInfo b;
            b.reason = Halt::Brk; b.word = w; b.imm = h & 0xFF; b.what = "bkpt";
            return b;
        }
        if ((h >> 8) == 0xBF) { // IT and hints
            const unsigned firstcond = (h >> 4) & 15, mask = h & 15;
            if (mask == 0) return Ok("hint"); // NOP YIELD WFE WFI SEV SEVL and NOP-compatible hints
            if (firstcond == 15 || (firstcond == 14 && __builtin_popcount(mask) != 1) || InIT()) return Unpred();
            if (!exec) return Ok("it");
            s.itstate = static_cast<u8>(h & 0xFF);
            return Ok("it"); // Step() does not advance ITSTATE after an IT instruction
        }
        return Undef();
    }
    // STM / LDM (A6.2)
    if ((h >> 12) == 0xC) {
        const bool load = (h >> 11) & 1;
        const unsigned rn = (h >> 8) & 7, list = h & 0xFF;
        if (list == 0) return Unpred();
        if (!load && ((list >> rn) & 1) && (list & ((1u << rn) - 1))) return Unpred(); // Rn not lowest
        if (!exec) return Ok(load ? "ldm" : "stm");
        const unsigned n = static_cast<unsigned>(__builtin_popcount(list));
        const u32 a = R(rn);
        u32 vals[8];
        if (load) {
            if (a & 3) return Fault(MemFault::Alignment, a, Access::Read); // LDM/STM need word alignment
            if (const auto f = m.Read(a, vals, 4 * n); f != MemFault::None) return Fault(f, a, Access::Read);
            unsigned k = 0;
            for (unsigned r = 0; r < 8; ++r) if ((list >> r) & 1) W(r, vals[k++]);
            if (!((list >> rn) & 1)) W(rn, a + 4 * n); // writeback unless Rn is loaded
        } else {
            unsigned k = 0;
            for (unsigned r = 0; r < 8; ++r) if ((list >> r) & 1) vals[k++] = R(r);
            if (a & 3) return Fault(MemFault::Alignment, a, Access::Write); // LDM/STM need word alignment
            if (const auto f = m.Write(a, vals, 4 * n); f != MemFault::None) return Fault(f, a, Access::Write);
            W(rn, a + 4 * n);
        }
        return Ok(load ? "ldm" : "stm");
    }
    // Conditional branch, UDF, SVC (A6.2.6)
    if ((h >> 12) == 0xD) {
        const unsigned cond = (h >> 8) & 15;
        if (cond == 14) return Undef(); // UDF
        if (cond == 15) {
            if (!exec) return Ok("svc");
            HaltInfo sv;
            sv.reason = Halt::Svc; sv.word = w; sv.imm = h & 0xFF; sv.what = "svc";
            return sv;
        }
        if (InIT()) return Unpred();
        if (!exec) return Ok("b");
        if (CondPassed(cond)) BranchWritePC(pc + 4 + static_cast<u32>(static_cast<i32>(static_cast<i8>(h & 0xFF)) * 2));
        return Ok("b");
    }
    // Unconditional branch
    if ((h >> 11) == 0x1C) {
        if (InIT() && !LastInIT()) return Unpred();
        if (!exec) return Ok("b");
        const i32 off = static_cast<i32>((h & 0x7FF) << 21) >> 20;
        BranchWritePC(pc + 4 + static_cast<u32>(off));
        return Ok("b");
    }
    return Undef();
}

// ---------------------------------------------------------------- 32-bit ----------------------
namespace {
const char* const kDpT[16] = {"and", "bic", "orr", "orn", "eor", nullptr, "pkh", nullptr,
                              "add", nullptr, "adc", "sbc", nullptr, "sub", "rsb", nullptr};
// T32 data-processing op -> DoDp op (A32 numbering); ORN handled separately
const int kDpMap[16] = {0, 14, 12, -2, 1, -1, -1, -1, 4, -1, 5, 6, -1, 2, 3, -1};
}

HaltInfo A32Exec::Thumb32() {
    const u32 h1 = w >> 16, h2 = w & 0xFFFF;
    const unsigned op1 = (h1 >> 11) & 3, op2 = (h1 >> 4) & 0x7F;

    // ---- data processing, shifted register or modified immediate (shared operand logic) ----
    auto dp = [&](unsigned op, bool S, unsigned rn, unsigned rd, u32 opnd, bool c, bool imm, unsigned shift_t, unsigned shift_n) -> HaltInfo {
        if (!kDpT[op] || op == 6) return Undef();
        const bool test = rd == 15 && S && (op == 0 || op == 4 || op == 8 || op == 13); // TST TEQ CMN CMP
        const bool mov = rn == 15 && (op == 2 || op == 3);                                    // MOV MVN (and shifts)
        if (!test && rd == 15) return Unpred();
        if (rd == 13) {
            // SP as destination: only ADD/SUB with SP as the first operand (and MOV, ARMv8 relaxation)
            if (!((op == 8 || op == 13) && rn == 13) && !(mov && op == 2)) return Unpred();
            if (!imm && (op == 8 || op == 13) && (shift_t != 0 || shift_n > 3)) return Unpred();
        }
        if (rn == 15 && !mov) return imm && (op == 8 || op == 13) ? Unpred() : Unpred();
        if (rn == 13 && !(op == 8 || op == 13) && !mov) return Unpred();
        if (op == 3) { // ORN / MVN
            const char* name = mov ? "mvn" : "orn";
            if (!exec) return Ok(name);
            const u32 r = mov ? ~opnd : (R(rn) | ~opnd);
            W(rd, r);
            if (S) { SetNZ(r); s.c = c; }
            return Ok(name);
        }
        const unsigned a32op = test ? (op == 0 ? 8 : op == 4 ? 9 : op == 8 ? 11 : 10) : (mov ? 13 : static_cast<unsigned>(kDpMap[op]));
        return DoDp(*this, a32op, S, mov ? 0 : rn, test ? 0 : rd, opnd, c, false);
    };

    if (op1 == 1) {
        if ((op2 & 0x64) == 0x00) { // load/store multiple (A6.3.5)
            const unsigned op = (h1 >> 7) & 3, rn = h1 & 15;
            const bool Wb = (h1 >> 5) & 1, L = (h1 >> 4) & 1;
            if (op == 0 || op == 3) return Unsup("SRS/RFE");
            const u32 list = h2;
            const unsigned n = static_cast<unsigned>(__builtin_popcount(list));
            if (rn == 15 || n < 2 || (list >> 13) & 1) return Unpred();
            if (L ? ((list >> 14) & 1 && (list >> 15) & 1) : ((list >> 15) & 1)) return Unpred();
            if (Wb && (list >> rn) & 1) return Unpred();
            if (L && (list >> 15) & 1 && InIT() && !LastInIT()) return Unpred();
            const bool ia = op == 1;
            const char* name = L ? (ia ? "ldm" : "ldmdb") : (ia ? "stm" : "stmdb");
            if (!exec) return Ok(name);
            const u32 base = R(rn), start = ia ? base : base - 4 * n;
            u32 vals[16];
            if (L) {
                if (start & 3) return Fault(MemFault::Alignment, start, Access::Read); // LDM/STM need word alignment
                if (const auto f = m.Read(start, vals, 4 * n); f != MemFault::None) return Fault(f, start, Access::Read);
                unsigned k = 0;
                u32 newpc = 0;
                for (unsigned r = 0; r < 16; ++r)
                    if ((list >> r) & 1) { if (r == 15) newpc = vals[k++]; else W(r, vals[k++]); }
                if (Wb) W(rn, ia ? base + 4 * n : start);
                if ((list >> 15) & 1) return LoadWritePC(newpc);
            } else {
                unsigned k = 0;
                for (unsigned r = 0; r < 15; ++r) if ((list >> r) & 1) vals[k++] = R(r);
                if (start & 3) return Fault(MemFault::Alignment, start, Access::Write); // LDM/STM need word alignment
                if (const auto f = m.Write(start, vals, 4 * n); f != MemFault::None) return Fault(f, start, Access::Write);
                if (Wb) W(rn, ia ? base + 4 * n : start);
            }
            return Ok(name);
        }
        if ((op2 & 0x64) == 0x04) { // load/store dual, exclusive, table branch (A6.3.6)
            const unsigned o1 = (h1 >> 7) & 3, o2 = (h1 >> 4) & 3, o3 = (h2 >> 4) & 15;
            const unsigned rn = h1 & 15, rt = h2 >> 12, r2 = (h2 >> 8) & 15, r0 = h2 & 15;
            if (o1 == 0 && o2 <= 1) { // STREX / LDREX (word, imm8 offset)
                const bool L = o2 == 1;
                const u32 off = (h2 & 0xFF) << 2;
                if (L) {
                    if (r2 != 15 || rt == 13 || rt == 15 || rn == 15) return Unpred();
                    if (!exec) return Ok("ldrex");
                    const u32 a = R(rn) + off;
                    if (a & 3) return Fault(MemFault::Alignment, a, Access::Read);
                    u32 v;
                    if (const auto f = m.Read(a, &v, 4); f != MemFault::None) return Fault(f, a, Access::Read);
                    W(rt, v);
                    s.excl_valid = true; s.excl_addr = a; s.excl_size = 4; s.excl_value[0] = v;
                    return Ok("ldrex");
                }
                const unsigned rd = r2;
                if (rd == 13 || rd == 15 || rt == 13 || rt == 15 || rn == 15 || rd == rn || rd == rt) return Unpred();
                if (!exec) return Ok("strex");
                const u32 a = R(rn) + off;
                if (a & 3) return Fault(MemFault::Alignment, a, Access::Write);
                bool pass = s.excl_valid && s.excl_addr == a && s.excl_size == 4;
                s.excl_valid = false;
                const u32 v = R(rt);
                if (pass) if (const auto f = m.CompareExchange(a, s.excl_value, &v, 4, pass); f != MemFault::None) return Fault(f, a, Access::Write);
                W(rd, pass ? 0 : 1);
                return Ok("strex");
            }
            if ((o1 & 2) || (o2 & 2)) { // LDRD / STRD (immediate, and literal)
                const bool P = (h1 >> 8) & 1, U = (h1 >> 7) & 1, Wb = (h1 >> 5) & 1, L = (h1 >> 4) & 1;
                if (!P && !Wb) return Undef(); // that space is the exclusives and TBB above
                const unsigned rt2 = r2;
                if (Wb && (rn == rt || rn == rt2)) return Unpred();
                if (Wb && rn == 15) return Unpred();
                if (rt == 13 || rt == 15 || rt2 == 13 || rt2 == 15 || (L && rt == rt2)) return Unpred();
                if (!L && rn == 15) return Unpred();
                const char* name = L ? "ldrd" : "strd";
                if (!exec) return Ok(name);
                const u32 off = (h2 & 0xFF) << 2;
                const u32 base = rn == 15 ? (pc + 4) & ~3u : R(rn);
                const u32 offaddr = U ? base + off : base - off;
                const u32 a = P ? offaddr : base;
                if (a & 3) return Fault(MemFault::Alignment, a, L ? Access::Read : Access::Write);
                if (L) {
                    u32 v[2];
                    if (const auto f = m.Read(a, v, 8); f != MemFault::None) return Fault(f, a, Access::Read);
                    W(rt, v[0]); W(rt2, v[1]);
                } else {
                    const u32 v[2] = {R(rt), R(rt2)};
                    if (const auto f = m.Write(a, v, 8); f != MemFault::None) return Fault(f, a, Access::Write);
                }
                if (Wb) W(rn, offaddr);
                return Ok(name);
            }
            // o1 == 01: byte/halfword/doubleword exclusives, ARMv8 acquire/release, TBB/TBH
            const bool L = o2 == 1;
            if (L && (o3 == 0 || o3 == 1)) { // TBB / TBH
                if ((h2 & 0xFFE0) != 0xF000 || rn == 13 || r0 == 13 || r0 == 15) return Unpred();
                if (InIT() && !LastInIT()) return Unpred();
                const bool half = o3 == 1;
                if (!exec) return Ok(half ? "tbh" : "tbb");
                const u32 a = R(rn) + (half ? R(r0) << 1 : R(r0));
                u32 v = 0;
                if (const auto f = m.Read(a, &v, half ? 2 : 1); f != MemFault::None) return Fault(f, a, Access::Read);
                BranchWritePC(pc + 4 + 2 * v);
                return Ok(half ? "tbh" : "tbb");
            }
            // o3: 01sz exclusive (sz 00 B 01 H 11 D), 10sz acquire/release, 11sz acquire/release exclusive
            const unsigned kind = o3 >> 2, sz = o3 & 3;
            if (kind == 0 || (kind == 1 && sz == 2) || (kind == 2 && sz == 3)) return Undef();
            static const unsigned bytes[4] = {1, 2, 4, 8};
            const unsigned nb = bytes[sz];
            const bool exclusive = kind != 2;
            static const char* const lnames[3][4] = {{"ldrexb", "ldrexh", "?", "ldrexd"}, {"ldab", "ldah", "lda", "?"}, {"ldaexb", "ldaexh", "ldaex", "ldaexd"}};
            static const char* const snames[3][4] = {{"strexb", "strexh", "?", "strexd"}, {"stlb", "stlh", "stl", "?"}, {"stlexb", "stlexh", "stlex", "stlexd"}};
            const char* name = (L ? lnames : snames)[kind - 1][sz];
            if (rn == 15) return Unpred();
            if (L) {
                if (r0 != 15 || (sz != 3 && r2 != 15)) return Unpred();
                if (rt == 13 || rt == 15 || (sz == 3 && (r2 == 13 || r2 == 15 || r2 == rt))) return Unpred();
                if (!exec) return Ok(name);
                const u32 a = R(rn);
                if (a & (nb - 1)) return Fault(MemFault::Alignment, a, Access::Read);
                u8 buf[8];
                if (const auto f = m.Read(a, buf, nb); f != MemFault::None) return Fault(f, a, Access::Read);
                u64 v = 0;
                std::memcpy(&v, buf, nb);
                W(rt, static_cast<u32>(v));
                if (sz == 3) W(r2, static_cast<u32>(v >> 32));
                if (exclusive) { s.excl_valid = true; s.excl_addr = a; s.excl_size = static_cast<u8>(nb); s.excl_value[0] = v; }
                return Ok(name);
            }
            const unsigned rd = r0;
            if (!exclusive && (rd != 15 || r2 != 15)) return Unpred();
            if (exclusive && sz != 3 && r2 != 15) return Unpred();
            if (rt == 13 || rt == 15 || (sz == 3 && (r2 == 13 || r2 == 15))) return Unpred();
            if (exclusive && (rd == 13 || rd == 15 || rd == rn || rd == rt || (sz == 3 && rd == r2))) return Unpred();
            if (!exec) return Ok(name);
            const u32 a = R(rn);
            if (a & (nb - 1)) return Fault(MemFault::Alignment, a, Access::Write);
            const u64 v = sz == 3 ? (u64{R(r2)} << 32) | R(rt) : R(rt);
            if (exclusive) {
                bool pass = s.excl_valid && s.excl_addr == a && s.excl_size == nb;
                s.excl_valid = false;
                if (pass) if (const auto f = m.CompareExchange(a, s.excl_value, &v, nb, pass); f != MemFault::None) return Fault(f, a, Access::Write);
                W(rd, pass ? 0 : 1);
                return Ok(name);
            }
            if (const auto f = m.Write(a, &v, nb); f != MemFault::None) return Fault(f, a, Access::Write);
            HostFence(); // STL, before a later LDA
            return Ok(name);
        }
        if ((op2 & 0x60) == 0x20) { // data processing (shifted register) (A6.3.11)
            const unsigned op = (h1 >> 5) & 15, rn = h1 & 15, rd = (h2 >> 8) & 15, rm = h2 & 15;
            const bool S = (h1 >> 4) & 1;
            const unsigned type = (h2 >> 4) & 3, imm5 = (((h2 >> 12) & 7) << 2) | ((h2 >> 6) & 3);
            if (h2 >> 15) return Unpred(); // (0)
            if (op == 6) { // PKHBT / PKHTB: same as A32
                if (S || (type & 1)) return Undef();
                if (rd == 13 || rd == 15 || rn == 13 || rn == 15 || rm == 13 || rm == 15) return Unpred();
                return Sub(0x06800010u | (rn << 16) | (rd << 12) | (imm5 << 7) | ((type >> 1) << 6) | rm, &A32Exec::Media);
            }
            if (rm == 13 || rm == 15) {
                // MOV.W with Rm = SP is allowed (ARMv8); everything else with SP/PC as Rm is UNPREDICTABLE
                if (!(rm == 13 && op == 2 && rn == 15 && imm5 == 0 && type == 0 && rd != 13 && rd != 15)) return Unpred();
            }
            bool c = s.c;
            const u32 opnd = exec ? ImmShiftC(R(rm), type, imm5, c) : 0;
            return dp(op, S, rn, rd, opnd, c, false, type, imm5);
        }
        return Coproc32(); // op2 = 1xxxxxx
    }

    if (op1 == 2 && !(h2 >> 15)) {
        if (!((op2 >> 5) & 1)) { // data processing (modified immediate) (A6.3.1)
            const unsigned op = (h1 >> 5) & 15, rn = h1 & 15, rd = (h2 >> 8) & 15;
            const bool S = (h1 >> 4) & 1;
            const u32 imm12 = (((h1 >> 10) & 1) << 11) | (((h2 >> 12) & 7) << 8) | (h2 & 0xFF);
            bool c, unp;
            const u32 imm = ThumbExpandImmC(imm12, s.c, c, unp);
            if (unp) return Unpred();
            if (op == 6) return Undef();
            return dp(op, S, rn, rd, imm, c, true, 0, 0);
        }
        // plain binary immediate (A6.3.3)
        const unsigned op = (h1 >> 4) & 0x1F, rn = h1 & 15, rd = (h2 >> 8) & 15;
        const u32 imm12 = (((h1 >> 10) & 1) << 11) | (((h2 >> 12) & 7) << 8) | (h2 & 0xFF);
        const unsigned imm3_2 = (((h2 >> 12) & 7) << 2) | ((h2 >> 6) & 3), low5 = h2 & 31;
        // Rd = SP is allowed only for ADDW / SUBW with Rn = SP (ADD/SUB SP plus immediate, T4/T3)
        if (rd == 15 || (rd == 13 && !((op == 0x00 || op == 0x0A) && rn == 13))) return Unpred();
        switch (op) {
        case 0x00: case 0x0A: { // ADDW / SUBW (Rn = PC: ADR)
            const bool sub = op == 0x0A;
            if (rn == 15) {
                if (!exec) return Ok("adr");
                const u32 base = (pc + 4) & ~3u;
                W(rd, sub ? base - imm12 : base + imm12);
                return Ok("adr");
            }
            if (!exec) return Ok(sub ? "subw" : "addw");
            W(rd, sub ? R(rn) - imm12 : R(rn) + imm12);
            return Ok(sub ? "subw" : "addw");
        }
        case 0x04: case 0x0C: { // MOVW / MOVT
            const bool t = op == 0x0C;
            if (!exec) return Ok(t ? "movt" : "movw");
            const u32 imm16 = (rn << 12) | imm12;
            W(rd, t ? (R(rd) & 0xFFFF) | (imm16 << 16) : imm16);
            return Ok(t ? "movt" : "movw");
        }
        case 0x10: case 0x12: case 0x18: case 0x1A: { // SSAT / SSAT16 / USAT / USAT16
            if (rn == 13 || rn == 15 || ((h1 >> 10) & 1) || ((h2 >> 5) & 1)) return Unpred();
            const bool u = op >= 0x18, sh = (op & 2) != 0;
            if (sh && imm3_2 == 0) { // SSAT16 / USAT16
                if (h2 & 0x30) return Unpred(); // (0)(0)
                return Sub((u ? 0x06E00F30u : 0x06A00F30u) | ((low5 & 15) << 16) | (rd << 12) | rn, &A32Exec::Media);
            }
            return Sub((u ? 0x06E00010u : 0x06A00010u) | (low5 << 16) | (rd << 12) | (imm3_2 << 7) | (u32{sh} << 6) | rn, &A32Exec::Media);
        }
        case 0x14: case 0x1C: // SBFX / UBFX
            if (rn == 13 || rn == 15 || ((h1 >> 10) & 1) || ((h2 >> 5) & 1)) return Unpred();
            return Sub((op == 0x1C ? 0x07E00050u : 0x07A00050u) | (low5 << 16) | (rd << 12) | (imm3_2 << 7) | rn, &A32Exec::Media);
        case 0x16: // BFI / BFC (Rn = PC)
            if (rn == 13 || ((h1 >> 10) & 1) || ((h2 >> 5) & 1)) return Unpred();
            return Sub(0x07C00010u | (low5 << 16) | (rd << 12) | (imm3_2 << 7) | rn, &A32Exec::Media);
        default: return Undef();
        }
    }

    if (op1 == 2) { // branches and miscellaneous control (A6.3.4); h2 bit 15 is 1
        const unsigned o1 = (h2 >> 12) & 7, op = (h1 >> 4) & 0x7F;
        const u32 S = (h1 >> 10) & 1, J1 = (h2 >> 13) & 1, J2 = (h2 >> 11) & 1;
        if ((o1 & 5) == 0) {
            if ((op & 0x38) != 0x38) { // B<c>.W (T3)
                if (InIT()) return Unpred();
                if (!exec) return Ok("b");
                const u32 imm = (S << 20) | (J2 << 19) | (J1 << 18) | ((h1 & 0x3F) << 12) | ((h2 & 0x7FF) << 1);
                const i32 off = static_cast<i32>(imm << 11) >> 11;
                if (CondPassed((h1 >> 6) & 15)) BranchWritePC(pc + 4 + static_cast<u32>(off));
                return Ok("b");
            }
            switch (op) {
            case 0x38: case 0x39: { // MSR (register), application level
                if ((h1 >> 4) & 1) return Unsup("MSR SPSR");
                const unsigned mask = (h2 >> 10) & 3, rn = h1 & 15;
                if ((h2 >> 8) & 3) return Unsup("MSR CPSR (system level)");
                if (mask == 0 || (h2 & 0x20FF) || rn == 13 || rn == 15) return Unpred();
                return Sub(0x0120F000u | (mask << 18) | rn, &A32Exec::Misc);
            }
            case 0x3A: // CPS and hints
                if (h2 & 0x0700) return Unsup("CPS");
                if (h2 & 0x0800 || (h1 & 0xF) != 0xF || (h2 & 0x2000)) return Unpred();
                return Ok("hint");
            case 0x3B: { // CLREX, DSB, DMB, ISB
                const unsigned o = (h2 >> 4) & 15;
                if ((h1 & 0xF) != 0xF || (h2 & 0x2F00) != 0x0F00) return Unpred();
                if (o == 2) { if ((h2 & 15) != 15) return Unpred(); if (exec) s.excl_valid = false; return Ok("clrex"); }
                if (o == 4) { if (exec) HostFence(); return Ok("dsb"); }
                if (o == 5) { if (exec) HostFence(); return Ok("dmb"); }
                if (o == 6) return Ok("isb");
                return Undef();
            }
            case 0x3C: { // BXJ: behaves as BX
                const unsigned rm = h1 & 15;
                if ((h2 & 0x2FFF) != 0x0F00 || rm == 13 || rm == 15) return Unpred();
                if (InIT() && !LastInIT()) return Unpred();
                if (!exec) return Ok("bxj");
                if (!BXWritePC(R(rm))) return Unsup("BXJ to an ARM address with bit 1 set (UNPREDICTABLE)");
                return Ok("bxj");
            }
            case 0x3D: return Unsup("SUBS PC, LR / ERET");
            case 0x3E: case 0x3F: { // MRS
                if ((h1 >> 4) & 1) return Unsup("MRS SPSR");
                const unsigned rd = (h2 >> 8) & 15;
                if ((h1 & 0xF) != 0xF || (h2 & 0x20FF) || rd == 13 || rd == 15) return Unpred();
                return Sub(0x010F0000u | (rd << 12), &A32Exec::Misc);
            }
            }
            if (o1 == 0 && op == 0x7E) return Unsup("HVC");
            if (o1 == 0 && op == 0x7F) return Unsup("SMC");
            return Undef();
        }
        if (o1 == 2 && op == 0x7F) return Undef(); // UDF (permanently undefined, T2)
        if (o1 == 2) return Undef();
        const u32 I1 = !(J1 ^ S), I2 = !(J2 ^ S);
        if ((o1 & 5) == 1) { // B.W (T4)
            if (InIT() && !LastInIT()) return Unpred();
            if (!exec) return Ok("b");
            const u32 imm = (S << 24) | (I1 << 23) | (I2 << 22) | ((h1 & 0x3FF) << 12) | ((h2 & 0x7FF) << 1);
            BranchWritePC(pc + 4 + static_cast<u32>(static_cast<i32>(imm << 7) >> 7));
            return Ok("b");
        }
        // BL (o1 1x1) and BLX immediate (o1 1x0)
        const bool blx = !(o1 & 1);
        if (InIT() && !LastInIT()) return Unpred();
        if (blx && (h2 & 1)) return Undef();
        if (!exec) return Ok(blx ? "blx" : "bl");
        const u32 imm = (S << 24) | (I1 << 23) | (I2 << 22) | ((h1 & 0x3FF) << 12) | ((h2 & 0x7FF) << 1);
        const u32 off = static_cast<u32>(static_cast<i32>(imm << 7) >> 7);
        W(14, (pc + 4) | 1);
        if (blx) { s.thumb = false; next = ((pc + 4) & ~3u) + off; }
        else BranchWritePC(pc + 4 + off);
        return Ok(blx ? "blx" : "bl");
    }

    // op1 == 3
    if ((op2 & 0x71) == 0x00 || (op2 & 0x67) == 0x01 || (op2 & 0x67) == 0x03 || (op2 & 0x67) == 0x05) {
        // load/store single (A6.3.7 - A6.3.10). Validity is decided first, so classification and
        // execution agree.
        const bool store = (op2 & 0x71) == 0x00;
        const unsigned rn = h1 & 15, rt = h2 >> 12, szf = (h1 >> 5) & 3;
        const bool sign = !store && ((h1 >> 8) & 1);
        if (store && szf == 3) return Undef();
        if (!store && szf == 2 && sign) return Undef(); // no signed word load
        if (store && rn == 15) return Undef();
        const unsigned size = 1u << szf;
        const bool imm12 = (h1 >> 7) & 1;
        // addressing form
        enum { Literal, Imm12, Imm8, Reg } form;
        bool P = true, U = true, Wb = false;
        if (rn == 15) form = Literal;
        else if (imm12) form = Imm12;
        else if ((h2 >> 11) & 1) {
            form = Imm8;
            P = (h2 >> 10) & 1; U = (h2 >> 9) & 1; Wb = (h2 >> 8) & 1;
            if (!P && !Wb) return Undef();
        } else {
            form = Reg;
            if ((h2 >> 6) & 0x1F) return Undef();
        }
        const bool unpriv = form == Imm8 && P && U && !Wb;
        // Rt = PC on a byte/halfword load is a preload hint in the non-writeback forms
        const char* hint = nullptr;
        if (!store && rt == 15 && size < 4) {
            const bool hint_form = form == Literal || form == Imm12 || form == Reg || (form == Imm8 && P && !U && !Wb);
            if (!hint_form) return Unpred();                     // writeback / unprivileged forms with Rt = PC
            if (size == 2 && !sign && form == Literal) return Unpred(); // PLD (literal) bit 5 is (0)
            hint = size == 1 ? (sign ? "pli" : "pld") : (sign ? "nop" : "pldw"); // signed halfword: unallocated hint, NOP
        }
        if (form == Reg && ((h2 & 15) == 13 || (h2 & 15) == 15)) return Unpred();
        if (hint) return Ok(hint);
        if (store && rt == 15) return Unpred();
        if (rt == 13 && size < 4) return Unpred();
        if (unpriv && (rt == 13 || rt == 15)) return Unpred();
        if (Wb && rn == rt) return Unpred();
        if (!store && rt == 15 && InIT() && !LastInIT()) return Unpred();
        const char* name = unpriv ? (store ? (size == 1 ? "strbt" : size == 2 ? "strht" : "strt") : (size == 1 ? (sign ? "ldrsbt" : "ldrbt") : size == 2 ? (sign ? "ldrsht" : "ldrht") : "ldrt"))
                                  : store ? (size == 1 ? "strb" : size == 2 ? "strh" : "str") : (size == 1 ? (sign ? "ldrsb" : "ldrb") : size == 2 ? (sign ? "ldrsh" : "ldrh") : "ldr");
        if (!exec) return Ok(name);
        u32 a = 0, wbval = 0;
        switch (form) {
        case Literal: { const u32 base = (pc + 4) & ~3u, imm = h2 & 0xFFF; a = imm12 ? base + imm : base - imm; break; }
        case Imm12: a = R(rn) + (h2 & 0xFFF); break;
        case Imm8: { const u32 imm = h2 & 0xFF, off = U ? R(rn) + imm : R(rn) - imm; a = P ? off : R(rn); wbval = off; break; }
        case Reg: a = R(rn) + (R(h2 & 15) << ((h2 >> 4) & 3)); break;
        }
        if (store) {
            const u32 v = R(rt);
            if (const auto f = m.Write(a, &v, size); f != MemFault::None) return Fault(f, a, Access::Write);
            if (Wb) W(rn, wbval);
            return Ok(name);
        }
        u32 v = 0;
        if (const auto f = m.Read(a, &v, size); f != MemFault::None) return Fault(f, a, Access::Read);
        if (sign) v = size == 1 ? static_cast<u32>(static_cast<i8>(v)) : static_cast<u32>(static_cast<i16>(v));
        if (Wb) W(rn, wbval);
        if (rt == 15) return LoadWritePC(v);
        W(rt, v);
        return Ok(name);
    }
    if ((op2 & 0x67) == 0x07) return Undef();
    if ((op2 & 0x71) == 0x10) return Coproc32(); // Advanced SIMD element/structure load/store
    if ((op2 & 0x70) == 0x20) { // data processing (register) (A6.3.12)
        const unsigned o1 = (h1 >> 4) & 15, o2 = (h2 >> 4) & 15, rn = h1 & 15, rd = (h2 >> 8) & 15, rm = h2 & 15;
        if ((h2 >> 12) != 15) return Undef();
        const bool bad = rd == 13 || rd == 15 || rm == 13 || rm == 15;
        if ((o1 & 8) == 0 && o2 == 0) { // LSL LSR ASR ROR (register)
            if (bad || rn == 13 || rn == 15) return Unpred();
            const bool S = o1 & 1;
            if (!exec) return Ok("shift");
            bool c;
            const u32 sh = ShiftC(R(rn), (o1 >> 1) & 3, R(rm) & 0xFF, s.c, c);
            return DoDp(*this, 13, S, 0, rd, sh, c, false);
        }
        if ((o1 & 8) == 0 && (o2 & 8)) { // extend and add
            static const unsigned a32o[8] = {3, 7, 0, 4, 2, 6, 99, 99};
            if (o1 > 5) return Undef();
            if (bad || rn == 13 || (o2 & 4)) return Unpred(); // hw2 bit 6 is (0)
            return Sub(0x06800070u | (a32o[o1] << 20) | (rn << 16) | (rd << 12) | ((o2 & 3) << 10) | rm, &A32Exec::Media);
        }
        if ((o1 & 8) && (o2 & 8) == 0 && (o2 & 4) == 0 ? true : false) {} // (fallthrough to the cases below)
        if ((o1 & 8) && (o2 & 0xC) <= 4 && o2 != 3 && o2 != 7 && (o2 & 8) == 0) { // parallel add/subtract
            static const int a32op[8] = {4, 0, 1, -1, 7, 3, 2, -1}; // T32 op1[2:0] -> A32 op2
            const int aop = a32op[o1 & 7];
            const unsigned kind = (o2 & 4 ? 4 : 0) + (o2 & 3) + 1; // S Q SH / U UQ UH
            if (aop < 0 || (o2 & 3) == 3) return Undef();
            if (bad || rn == 13 || rn == 15) return Unpred();
            return Sub(0x06000F10u | (kind << 20) | (rn << 16) | (rd << 12) | (static_cast<u32>(aop) << 5) | rm, &A32Exec::Media);
        }
        if ((o1 & 0xC) == 8 && (o2 & 0xC) == 8) { // miscellaneous (A6.3.15)
            const unsigned a = o1 & 3, b = o2 & 3;
            if (bad || rn == 13 || rn == 15) return Unpred();
            if (a == 0) { // QADD QDADD QSUB QDSUB: T32 Rn = h1, Rm = h2
                static const unsigned qop[4] = {0, 2, 1, 3};
                return Sub(0x01000050u | (qop[b] << 21) | (rn << 16) | (rd << 12) | rm, &A32Exec::Misc);
            }
            if (a == 2 && b == 0) return Sub(0x06800FB0u | (rn << 16) | (rd << 12) | rm, &A32Exec::Media); // SEL
            if (rn != rm) return Unpred(); // REV.., CLZ: Rm appears twice in the encoding
            if (a == 1) { // REV REV16 RBIT REVSH
                static const u32 enc[4] = {0x06BF0F30u, 0x06BF0FB0u, 0x06FF0F30u, 0x06FF0FB0u};
                return Sub(enc[b] | (rd << 12) | rm, &A32Exec::Media);
            }
            if (a == 3 && b == 0) return Sub(0x016F0F10u | (rd << 12) | rm, &A32Exec::Misc);                // CLZ
            return Undef();
        }
        if ((o1 & 0xE) == 0xC && (o2 & 0xC) == 8) { // CRC32 / CRC32C (op1 110C, op2 10sz)
            const unsigned sz = o2 & 3, c = o1 & 1;
            if (sz == 3) return Unpred();
            if (bad || rn == 13 || rn == 15) return Unpred();
            if (InIT()) return Unpred();
            return Sub(0x01000040u | (sz << 21) | (rn << 16) | (rd << 12) | (c << 9) | rm, &A32Exec::Misc);
        }
        return Undef();
    }
    if ((op2 & 0x78) == 0x30) { // multiply, multiply accumulate, absolute difference (A6.3.16)
        const unsigned o1 = (h1 >> 4) & 7, rn = h1 & 15, ra = h2 >> 12, rd = (h2 >> 8) & 15, o2 = (h2 >> 4) & 3, rm = h2 & 15;
        if ((h2 >> 6) & 3) return Undef();
        if (rd == 13 || rd == 15 || rn == 13 || rn == 15 || rm == 13 || rm == 15 || ra == 13) return Unpred();
        const u32 base = (rd << 16) | (rm << 8) | rn;
        switch (o1) {
        case 0:
            if (o2 == 0) return Sub(0x00000090u | (ra == 15 ? 0 : (0x00200000u | (ra << 12))) | base, &A32Exec::Multiply); // MUL / MLA
            if (o2 == 1) { if (ra == 15) return Unpred(); return Sub(0x00600090u | (ra << 12) | base, &A32Exec::Multiply); } // MLS
            return Undef();
        case 1: // SMLA<x><y> / SMUL<x><y>: N = bit 5 (Rn half), M = bit 4 (Rm half)
            return Sub((ra == 15 ? 0x01600080u : (0x01000080u | (ra << 12))) | ((o2 & 2) ? 0x20u : 0) | ((o2 & 1) ? 0x40u : 0) | base, &A32Exec::HalfMul);
        case 2: case 4: // SMLAD/SMUAD, SMLSD/SMUSD (bit 4 = X)
            if (o2 & 2) return Undef();
            return Sub(0x07000010u | ((ra == 15 ? 15u : ra) << 12) | (o1 == 4 ? 0x40u : 0) | ((o2 & 1) ? 0x20u : 0) | base, &A32Exec::Media);
        case 3: // SMLAW<y> / SMULW<y> (bit 4 = M)
            if (o2 & 2) return Undef();
            return Sub(0x01200080u | (ra == 15 ? 0x20u : (ra << 12)) | ((o2 & 1) ? 0x40u : 0) | base, &A32Exec::HalfMul);
        case 5: case 6: // SMMLA/SMMUL, SMMLS (bit 4 = R)
            if (o2 & 2) return Undef();
            if (o1 == 6 && ra == 15) return Unpred();
            return Sub(0x07500010u | (ra << 12) | (o1 == 6 ? 0xC0u : 0) | ((o2 & 1) ? 0x20u : 0) | base, &A32Exec::Media);
        default: // USADA8 / USAD8
            if (o2 != 0) return Undef();
            return Sub(0x07800010u | (ra << 12) | base, &A32Exec::Media);
        }
    }
    if ((op2 & 0x78) == 0x38) { // long multiply, long multiply accumulate, divide (A6.3.17)
        const unsigned o1 = (h1 >> 4) & 7, rn = h1 & 15, rlo = h2 >> 12, rhi = (h2 >> 8) & 15, o2 = (h2 >> 4) & 15, rm = h2 & 15;
        if (rn == 13 || rn == 15 || rm == 13 || rm == 15) return Unpred();
        if (o1 == 1 || o1 == 3) { // SDIV / UDIV: Rd = rhi field, rlo must be 1111
            if (o2 != 15) return Undef();
            if (rlo != 15) return Unpred();
            if (rhi == 13 || rhi == 15) return Unpred();
            return Sub((o1 == 3 ? 0x0730F010u : 0x0710F010u) | (rhi << 16) | (rm << 8) | rn, &A32Exec::Media);
        }
        if (rlo == 13 || rlo == 15 || rhi == 13 || rhi == 15 || rlo == rhi) return Unpred();
        const u32 regs = (rhi << 16) | (rlo << 12) | (rm << 8) | rn;
        switch (o1) {
        case 0: if (o2) return Undef(); return Sub(0x00C00090u | regs, &A32Exec::Multiply); // SMULL
        case 2: if (o2) return Undef(); return Sub(0x00800090u | regs, &A32Exec::Multiply); // UMULL
        case 4:
            if (o2 == 0) return Sub(0x00E00090u | regs, &A32Exec::Multiply);                                   // SMLAL
            if ((o2 & 0xC) == 8) return Sub(0x01400080u | ((o2 & 2) ? 0x20u : 0) | ((o2 & 1) ? 0x40u : 0) | regs, &A32Exec::HalfMul); // SMLAL<x><y>
            if ((o2 & 0xE) == 0xC) return Sub(0x07400010u | ((o2 & 1) ? 0x20u : 0) | regs, &A32Exec::Media); // SMLALD
            return Undef();
        case 5:
            if ((o2 & 0xE) == 0xC) return Sub(0x07400050u | ((o2 & 1) ? 0x20u : 0) | regs, &A32Exec::Media); // SMLSLD
            return Undef();
        case 6:
            if (o2 == 0) return Sub(0x00A00090u | regs, &A32Exec::Multiply);  // UMLAL
            if (o2 == 6) return Sub(0x00400090u | regs, &A32Exec::Multiply);  // UMAAL
            return Undef();
        default: return Undef();
        }
    }
    return Coproc32(); // op2 = 1xxxxxx
}

// Coprocessor, floating-point and Advanced SIMD space (A6.3.18). These T32 encodings are the A32 ones
// with the condition field replaced: hw1 111T 11xx is A32 cond 111T (T = 1: the unconditional
// space), except Advanced SIMD data processing (T32 111U 1111 = A32 1111 001U) and element /
// structure loads and stores (T32 1111 1001 xxx0 = A32 1111 0100 xxx0).
HaltInfo A32Exec::Coproc32() {
    const u32 h1 = w >> 16;
    const bool T = (h1 >> 12) & 1;
    // Advanced SIMD instructions are unconditional; inside an IT block they are UNPREDICTABLE
    if (((h1 & 0xEF00) == 0xEF00 || (h1 & 0xFF10) == 0xF900) && InIT()) return Unpred();
    if ((h1 & 0xEF00) == 0xEF00) // Advanced SIMD data processing: 111U 1111 -> 1111 001U
        return SubRaw(0xF2000000u | (u32{T} << 24) | (w & 0x00FFFFFF), &A32Exec::Neon);
    if ((h1 & 0xFF10) == 0xF900) // element / structure load/store: 1111 1001 xxx0 -> 1111 0100 xxx0
        return SubRaw(0xF4000000u | (w & 0x00FFFFFF), &A32Exec::NeonLdSt);
    const u32 a32 = ((T ? 0xFu : 0xEu) << 28) | (w & 0x0FFFFFFF);
    return SubRaw(a32, T ? &A32Exec::Unconditional : &A32Exec::Coproc);
}

} // namespace nexus::cpu
