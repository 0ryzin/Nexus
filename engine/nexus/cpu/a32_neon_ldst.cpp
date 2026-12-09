// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS AArch32 reference interpreter: Advanced SIMD element and structure loads and stores
// (VLD1-VLD4 / VST1-VST4: multiple structures, single lane, all lanes). Original NEXUS code written
// from the Arm ARM encoding tables (A7.7) and pseudocode, including each form's UNDEFINED/UNPREDICTABLE
// rules and alignment (an address not aligned as the align field requests is an alignment fault).
#include "cpu/a32_exec.h"

namespace nexus::cpu {

HaltInfo A32Exec::NeonLdSt() {
    const bool A = Bit(w, 23), L = Bit(w, 21);
    const unsigned rn = Bits(w, 19, 16), rm = Bits(w, 3, 0);
    const unsigned d = (Bit(w, 22) << 4) | Bits(w, 15, 12);
    if (Bit(w, 20)) return Undef();
    u8* const regs = reinterpret_cast<u8*>(&s.vreg[0][0]);
    auto elem = [&](unsigned dr, unsigned esz, unsigned e) { return regs + 8 * dr + esz * e; };

    unsigned nstruct, esz, alignment = 1, total = 0;
    // a list of (register, element index) slots in memory order, plus whether to replicate (all lanes)
    unsigned slot_reg[64], slot_idx[64], nslots = 0;
    bool all_lanes = false;
    unsigned all_regs[8], n_all = 0; // for all-lanes: the registers of each structure member
    const char* name;
    if (!A) { // multiple structures
        const unsigned type = Bits(w, 11, 8), size = Bits(w, 7, 6), align = Bits(w, 5, 4);
        esz = 1u << size;
        unsigned regs_n = 1, inc = 1;
        switch (type) {
        case 7: nstruct = 1; regs_n = 1; if (align & 2) return Undef(); break;
        case 10: nstruct = 1; regs_n = 2; if (align == 3) return Undef(); break;
        case 6: nstruct = 1; regs_n = 3; if (align & 2) return Undef(); break;
        case 2: nstruct = 1; regs_n = 4; break;
        case 8: case 9: nstruct = 2; regs_n = 1; inc = type == 8 ? 1 : 2; if (size == 3 || align == 3) return Undef(); break;
        case 3: nstruct = 2; regs_n = 2; inc = 2; if (size == 3) return Undef(); break;
        case 4: case 5: nstruct = 3; inc = type == 4 ? 1 : 2; if (size == 3 || (align & 2)) return Undef(); break;
        case 0: case 1: nstruct = 4; inc = type == 0 ? 1 : 2; if (size == 3) return Undef(); break;
        default: return Undef();
        }
        alignment = align ? 4u << align : 1;
        const unsigned elements = 8 / esz;
        if (nstruct == 1) {
            if (d + regs_n > 32) return Unpred();
            for (unsigned r = 0; r < regs_n; ++r)
                for (unsigned e = 0; e < elements; ++e) { slot_reg[nslots] = d + r; slot_idx[nslots++] = e; }
        } else {
            if (d + (nstruct - 1) * inc + (regs_n - 1) > 31) return Unpred();
            for (unsigned r = 0; r < regs_n; ++r)
                for (unsigned e = 0; e < elements; ++e)
                    for (unsigned k = 0; k < nstruct; ++k) { slot_reg[nslots] = d + r + k * inc; slot_idx[nslots++] = e; }
        }
        static const char* const nm[2][4] = {{"vst1", "vst2", "vst3", "vst4"}, {"vld1", "vld2", "vld3", "vld4"}};
        name = nm[L][nstruct - 1];
    } else {
        const unsigned size = Bits(w, 11, 10);
        nstruct = Bits(w, 9, 8) + 1;
        static const char* const nm[2][4] = {{"vst1", "vst2", "vst3", "vst4"}, {"vld1", "vld2", "vld3", "vld4"}};
        name = nm[L][nstruct - 1];
        if (size == 3) { // all lanes (loads only)
            if (!L) return Undef();
            const unsigned sz = Bits(w, 7, 6);
            const bool T = Bit(w, 5), a = Bit(w, 4);
            unsigned inc = T ? 2 : 1;
            esz = 1u << sz;
            switch (nstruct) {
            case 1:
                if (sz == 3 || (sz == 0 && a)) return Undef();
                alignment = a ? esz : 1;
                if (d + (T ? 2 : 1) > 32) return Unpred();
                n_all = T ? 2 : 1; all_regs[0] = d; all_regs[1] = d + 1; // VLD1: one element replicated into 1 or 2 registers
                break;
            case 2:
                if (sz == 3) return Undef();
                alignment = a ? 2 * esz : 1;
                break;
            case 3:
                if (sz == 3 || a) return Undef();
                break;
            default:
                if (sz == 3 && !a) return Undef();
                if (sz == 3) { esz = 4; alignment = 16; }
                else alignment = a ? (sz == 2 ? 8 : 4 * esz) : 1;
                break;
            }
            all_lanes = true;
            if (nstruct > 1) {
                if (d + (nstruct - 1) * inc > 31) return Unpred();
                n_all = nstruct;
                for (unsigned k = 0; k < nstruct; ++k) all_regs[k] = d + k * inc;
            }
            total = nstruct == 1 ? esz : nstruct * esz;
        } else { // single lane
            esz = 1u << size;
            const unsigned ia = Bits(w, 7, 4);
            unsigned index = 0, inc = 1;
            switch (nstruct) {
            case 1:
                if (size == 0) { if (ia & 1) return Undef(); index = ia >> 1; }
                else if (size == 1) { if (ia & 2) return Undef(); index = ia >> 2; alignment = (ia & 1) ? 2 : 1; }
                else { if (ia & 4) return Undef(); if ((ia & 3) != 0 && (ia & 3) != 3) return Undef(); index = ia >> 3; alignment = (ia & 3) ? 4 : 1; }
                break;
            case 2:
                if (size == 0) { index = ia >> 1; alignment = (ia & 1) ? 2 : 1; }
                else if (size == 1) { index = ia >> 2; inc = (ia & 2) ? 2 : 1; alignment = (ia & 1) ? 4 : 1; }
                else { if (ia & 2) return Undef(); index = ia >> 3; inc = (ia & 4) ? 2 : 1; alignment = (ia & 1) ? 8 : 1; }
                break;
            case 3:
                if (size == 0) { if (ia & 1) return Undef(); index = ia >> 1; }
                else if (size == 1) { if (ia & 1) return Undef(); index = ia >> 2; inc = (ia & 2) ? 2 : 1; }
                else { if (ia & 3) return Undef(); index = ia >> 3; inc = (ia & 4) ? 2 : 1; }
                break;
            default:
                if (size == 0) { index = ia >> 1; alignment = (ia & 1) ? 4 : 1; }
                else if (size == 1) { index = ia >> 2; inc = (ia & 2) ? 2 : 1; alignment = (ia & 1) ? 8 : 1; }
                else { if ((ia & 3) == 3) return Undef(); index = ia >> 3; inc = (ia & 4) ? 2 : 1; alignment = (ia & 3) ? (4u << (ia & 3)) : 1; }
                break;
            }
            if (d + (nstruct - 1) * inc > 31) return Unpred();
            for (unsigned k = 0; k < nstruct; ++k) { slot_reg[nslots] = d + k * inc; slot_idx[nslots++] = index; }
        }
    }
    if (rn == 15) return Unpred();
    if (!all_lanes) total = nslots * esz;
    if (!exec) return Ok(name);
    const u32 base = R(rn);
    if (base % alignment) return Fault(MemFault::Alignment, base, L ? Access::Read : Access::Write);
    if (all_lanes) {
        u8 buf[16];
        if (const auto f = m.Read(base, buf, total); f != MemFault::None) return Fault(f, base, Access::Read);
        if (nstruct == 1) {
            for (unsigned r = 0; r < n_all; ++r)
                for (unsigned e = 0; e < 8 / esz; ++e) std::memcpy(elem(all_regs[r], esz, e), buf, esz);
        } else {
            for (unsigned k = 0; k < nstruct; ++k)
                for (unsigned e = 0; e < 8 / esz; ++e) std::memcpy(elem(all_regs[k], esz, e), buf + k * esz, esz);
        }
    } else {
        u8 buf[256];
        if (L) {
            if (const auto f = m.Read(base, buf, total); f != MemFault::None) return Fault(f, base, Access::Read);
            for (unsigned i = 0; i < nslots; ++i) std::memcpy(elem(slot_reg[i], esz, slot_idx[i]), buf + i * esz, esz);
        } else {
            for (unsigned i = 0; i < nslots; ++i) std::memcpy(buf + i * esz, elem(slot_reg[i], esz, slot_idx[i]), esz);
            if (const auto f = m.Write(base, buf, total); f != MemFault::None) return Fault(f, base, Access::Write);
        }
    }
    if (rm != 15) W(rn, base + (rm == 13 ? total : R(rm)));
    return Ok(name);
}

} // namespace nexus::cpu
