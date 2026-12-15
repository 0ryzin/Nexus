// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Maxwell instruction decoding: the opcode map as NEXUS's own table. Original NEXUS code.
// Each row is (value, mask) over the instruction's top 16 bits, or over all 64 bits where lower
// bits take part. Rows are tried from the most specific mask to the least, so an instruction
// matches the narrowest row that fits it.
#include <algorithm>
#include <array>
#include <bit>
#include <vector>

#include "gpu/shader/maxwell_isa.h"

namespace nexus::gpu::shader {

namespace {

struct Row {
    u64 value, mask;
    Op op;
    Form form;
};

constexpr u64 Top(u32 v) { return u64{v} << 48; }

std::vector<Row> BuildTable() {
    std::vector<Row> t;
    auto add = [&](u32 v, u32 m, Op op, Form f) { t.push_back({Top(v), Top(m), op, f}); };
    auto add64 = [&](u64 v, u64 m, Op op, Form f) { t.push_back({v, m, op, f}); };
    // Two-source instructions with the usual three forms: register 0x5Cxx, constant buffer 0x4Cxx,
    // immediate 0x38xx (bit 56 belongs to the immediate, hence the 0xFEF8 mask).
    auto triple = [&](u32 low, Op op, bool cbuf = true, bool imm = true) {
        add(0x5C00 | low, 0xFFF8, op, Form::Reg);
        if (cbuf) add(0x4C00 | low, 0xFFF8, op, Form::Cbuf);
        if (imm) add(0x3800 | low, 0xFEF8, op, Form::Imm);
    };
    triple(0xF8, Op::SHF_R, false);
    triple(0xF0, Op::R2P);
    triple(0xE8, Op::P2R);
    triple(0xE0, Op::I2I);
    triple(0xB8, Op::I2F);
    triple(0xB0, Op::F2I);
    triple(0xA8, Op::F2F);
    triple(0xA0, Op::SEL);
    triple(0x98, Op::MOV);
    triple(0x90, Op::RRO);
    triple(0x88, Op::FCHK);
    triple(0x80, Op::DMUL);
    triple(0x70, Op::DADD);
    triple(0x68, Op::FMUL);
    triple(0x60, Op::FMNMX);
    triple(0x58, Op::FADD);
    triple(0x50, Op::DMNMX);
    triple(0x48, Op::SHL);
    triple(0x40, Op::LOP);
    triple(0x38, Op::IMUL);
    triple(0x30, Op::FLO);
    triple(0x28, Op::SHR);
    triple(0x20, Op::IMNMX);
    triple(0x18, Op::ISCADD);
    triple(0x10, Op::IADD);
    triple(0x08, Op::POPC);
    triple(0x00, Op::BFE);
    add(0x5CC0, 0xFFF0, Op::IADD3, Form::Reg);
    add(0x4CC0, 0xFFF0, Op::IADD3, Form::Cbuf);
    add(0x38C0, 0xFEF0, Op::IADD3, Form::Imm);
    // the 0x5Bxx / 0x4Bxx / 0x36xx group, several with a constant-buffer C form at 0x53xx
    auto group = [&](u32 low, u32 m, Op op, bool regcbuf) {
        add(0x5B00 | low, m, op, Form::Reg);
        add(0x4B00 | low, m, op, Form::Cbuf);
        add(0x3600 | low, m & 0xFEFF, op, Form::Imm);
        if (regcbuf) add(0x5300 | low, m, op, Form::RegCbuf);
    };
    add(0x5BF8, 0xFFF8, Op::SHF_L, Form::Reg);
    add(0x36F8, 0xFEF8, Op::SHF_L, Form::Imm);
    add(0x5BF0, 0xFFF8, Op::BFI, Form::Reg);
    add(0x4BF0, 0xFFF8, Op::BFI, Form::Cbuf);
    add(0x36F0, 0xFEF8, Op::BFI, Form::Imm);
    add(0x53F0, 0xFFF8, Op::BFI, Form::RegCbuf);
    add(0x5BE0, 0xFFF8, Op::LOP3, Form::Reg);
    add(0x3C00, 0xFC00, Op::LOP3, Form::Imm);
    add(0x0200, 0xFE00, Op::LOP3, Form::Cbuf);
    add(0x5BD8, 0xFFF8, Op::LEA_HI, Form::Reg);
    add(0x5BD0, 0xFFF8, Op::LEA, Form::Reg);
    add(0x4BD0, 0xFFF0, Op::LEA, Form::Cbuf);
    add(0x36D0, 0xFEF8, Op::LEA, Form::Imm);
    add(0x1800, 0xFC00, Op::LEA_HI, Form::Cbuf);
    group(0xC0, 0xFFF0, Op::PRMT, true);
    group(0xB0, 0xFFF0, Op::FSETP, false);
    group(0xA0, 0xFFF0, Op::FCMP, true);
    group(0x80, 0xFFF0, Op::DSETP, false);
    group(0x70, 0xFFF0, Op::DFMA, true);
    group(0x60, 0xFFF0, Op::ISETP, false);
    group(0x50, 0xFFF0, Op::ISET, false);
    group(0x40, 0xFFF0, Op::ICMP, true);
    add(0x5B00, 0xFFC0, Op::XMAD, Form::Reg);
    add(0x4E00, 0xFE00, Op::XMAD, Form::Cbuf);
    add(0x3600, 0xFEC0, Op::XMAD, Form::Imm);
    add(0x5100, 0xFF80, Op::XMAD, Form::RegCbuf);
    // three-source multiply-adds: 0x5Axx/0x59xx register, 0x4Axx/0x49xx cbuf, 0x34xx/0x32xx
    // immediate, 0x52xx/0x51xx constant-buffer C
    auto fma = [&](u32 reg, u32 cb, u32 imm, u32 rc, Op op) {
        add(reg, 0xFF80, op, Form::Reg);
        add(cb, 0xFF80, op, Form::Cbuf);
        add(imm, 0xFE80, op, Form::Imm);
        if (rc) add(rc, 0xFF80, op, Form::RegCbuf);
    };
    fma(0x5A80, 0x4A80, 0x3480, 0x5280, Op::IMADSP);
    fma(0x5A00, 0x4A00, 0x3400, 0x5200, Op::IMAD);
    fma(0x5980, 0x4980, 0x3280, 0x5180, Op::FFMA);
    fma(0x5900, 0x4900, 0x3200, 0, Op::DSET);
    add(0x5800, 0xFF00, Op::FSET, Form::Reg);
    add(0x4800, 0xFE00, Op::FSET, Form::Cbuf);
    add(0x3000, 0xFE00, Op::FSET, Form::Imm);
    // video instructions
    add(0x5F00, 0xFF00, Op::VMAD, Form::None);
    add(0x5700, 0xFF00, Op::VSHL, Form::None);
    add(0x5600, 0xFF00, Op::VSHR, Form::None);
    add(0x5400, 0xFF00, Op::VABSDIFF, Form::None);
    add(0x53F8, 0xFFF8, Op::IDP, Form::Reg);
    add(0x53D8, 0xFFF8, Op::IDP, Form::Imm);
    add(0x5000, 0xFF80, Op::VABSDIFF4, Form::None);
    add(0x50F0, 0xFFF8, Op::VSETP, Form::None);
    add(0x4000, 0xFE00, Op::VSET, Form::None);
    add(0x3A00, 0xFE00, Op::VMNMX, Form::None);
    add(0x2000, 0xFC00, Op::VADD, Form::None);
    // miscellaneous register instructions
    add(0x50F8, 0xFFF8, Op::FSWZADD, Form::None);
    add(0x50E0, 0xFFF8, Op::VOTE, Form::None);
    add(0x50D8, 0xFFF8, Op::VOTE, Form::None);
    add(0x50D0, 0xFFF8, Op::LEPC, Form::None);
    add(0x50C8, 0xFFF8, Op::CS2R, Form::None);
    add(0x50B0, 0xFFF8, Op::NOP, Form::None);
    add(0x50A0, 0xFFF8, Op::CSETP, Form::None);
    add(0x5098, 0xFFF8, Op::CSET, Form::None);
    add(0x5090, 0xFFF8, Op::PSETP, Form::None);
    add(0x5088, 0xFFF8, Op::PSET, Form::None);
    add(0x5080, 0xFFF8, Op::MUFU, Form::None);
    // half-precision pairs (operand forms are decoded with their translation)
    add(0x5D20, 0xFFF8, Op::HSETP2, Form::Reg);
    add(0x5D18, 0xFFF8, Op::HSET2, Form::Reg);
    add(0x5D10, 0xFFF8, Op::HADD2, Form::Reg);
    add(0x5D08, 0xFFF8, Op::HMUL2, Form::Reg);
    add(0x5D00, 0xFFF8, Op::HFMA2, Form::Reg);
    add(0x7E80, 0xFE80, Op::HSETP2, Form::None);
    add(0x7E00, 0xFE80, Op::HSETP2, Form::None);
    add(0x7C80, 0xFE80, Op::HSET2, Form::None);
    add(0x7C00, 0xFE80, Op::HSET2, Form::None);
    add(0x7A80, 0xFE80, Op::HADD2, Form::None);
    add(0x7A00, 0xFE80, Op::HADD2, Form::None);
    add(0x7880, 0xFE80, Op::HMUL2, Form::None);
    add(0x7800, 0xFE80, Op::HMUL2, Form::None);
    add(0x7080, 0xF880, Op::HFMA2, Form::None);
    add(0x7000, 0xF880, Op::HFMA2, Form::None);
    add(0x6080, 0xF880, Op::HFMA2, Form::None);
    add(0x2C00, 0xFE00, Op::HADD2_32I, Form::Imm32);
    add(0x2A00, 0xFE00, Op::HMUL2_32I, Form::Imm32);
    add(0x2800, 0xFE00, Op::HFMA2_32I, Form::Imm32);
    // 32-bit immediates
    add(0x1F00, 0xFF00, Op::IMUL32I, Form::Imm32);
    add(0x1E00, 0xFF00, Op::FMUL32I, Form::Imm32);
    add(0x1D80, 0xFF80, Op::IADD32I, Form::Imm32);
    add(0x1C00, 0xFE80, Op::IADD32I, Form::Imm32);
    add(0x1400, 0xFC00, Op::ISCADD32I, Form::Imm32);
    add(0x1000, 0xFC00, Op::IMAD32I, Form::Imm32);
    add(0x0C00, 0xFC00, Op::FFMA32I, Form::Imm32);
    add(0x0800, 0xFC00, Op::FADD32I, Form::Imm32);
    add(0x0400, 0xFC00, Op::LOP32I, Form::Imm32);
    add(0x0100, 0xFFF0, Op::MOV32I, Form::Imm32);
    // geometry output, barriers, special registers
    add(0xFBE0, 0xFFF8, Op::OUT, Form::Reg);
    add(0xF6E0, 0xFEF8, Op::OUT, Form::Imm);
    add(0xEBE0, 0xFFF8, Op::OUT, Form::Cbuf);
    add(0xF0F8, 0xFFF8, Op::SYNC, Form::None);
    add(0xF0F0, 0xFFF8, Op::DEPBAR, Form::None);
    add(0xF0C8, 0xFFF8, Op::S2R, Form::None);
    add(0xF0C0, 0xFFF8, Op::R2B, Form::None);
    add(0xF0B8, 0xFFF8, Op::B2R, Form::None);
    add(0xF0A8, 0xFFF8, Op::BAR, Form::None);
    // memory
    add(0xEFF0, 0xFFF8, Op::AST, Form::None);
    add(0xEFE8, 0xFFF8, Op::PIXLD, Form::None);
    add(0xEFD8, 0xFFF8, Op::ALD, Form::None);
    add(0xEFD0, 0xFFF8, Op::ISBERD, Form::None);
    add(0xEFA0, 0xFFF8, Op::AL2P, Form::None);
    add(0xEF98, 0xFFF8, Op::MEMBAR, Form::None);
    add(0xEF90, 0xFFF8, Op::LDC, Form::None);
    add(0xEF80, 0xFFE0, Op::CCTLL, Form::None);
    add(0xEF60, 0xFFE0, Op::CCTL, Form::None);
    add(0xEF58, 0xFFF8, Op::STS, Form::None);
    add(0xEF50, 0xFFF8, Op::STL, Form::None);
    add(0xEF48, 0xFFF8, Op::LDS, Form::None);
    add(0xEF40, 0xFFF8, Op::LDL, Form::None);
    add(0xEF10, 0xFFF8, Op::SHFL, Form::None);
    add(0xEEF0, 0xFFF0, Op::ATOM_CAS, Form::None);
    add(0xEED8, 0xFFF8, Op::STG, Form::None);
    add(0xEED0, 0xFFF8, Op::LDG, Form::None);
    add(0xEEC8, 0xFFF8, Op::LDG, Form::None);
    add(0xEEA0, 0xFFF8, Op::STP, Form::None);
    add(0xEE00, 0xFF80, Op::ATOMS_CAS, Form::None);
    add(0xED00, 0xFF00, Op::ATOM, Form::None);
    add(0xEC00, 0xFF00, Op::ATOMS, Form::None);
    add(0xEBF8, 0xFFF8, Op::RED, Form::None);
    add(0xEBF0, 0xFFF9, Op::CCTLT, Form::None);
    add(0xEB40, 0xFFE0, Op::SURED, Form::None);
    add(0xEB20, 0xFFE0, Op::SUST, Form::None);
    add(0xEB00, 0xFFE0, Op::SULD, Form::None);
    add(0xEAC0, 0xFFE0, Op::SUATOM, Form::None);
    add(0xEA80, 0xFFC0, Op::SUATOM, Form::None);
    add(0xEA60, 0xFFE0, Op::SUATOM, Form::None);
    add(0xEA00, 0xFFC0, Op::SUATOM, Form::None);
    add(0xA000, 0xE000, Op::ST, Form::None);
    add(0x8000, 0xE000, Op::LD, Form::None);
    // attribute interpolation: the plain form requires RZ in bits 15:8 unless bit 38 (indexed) is set
    add64(0xE00000000000FF00ull, 0xFF0000400000FF00ull, Op::IPA, Form::None);
    add64(0xE000004000000000ull, 0xFF00004000000000ull, Op::IPA, Form::None);
    // control flow; bit 5 selects a constant-buffer target for the stack and call instructions
    add(0xE3A0, 0xFFF0, Op::BPT, Form::None);
    add(0xE390, 0xFFF0, Op::IDE, Form::None);
    add(0xE380, 0xFFF0, Op::RAM, Form::None);
    add(0xE370, 0xFFF0, Op::SAM, Form::None);
    add(0xE360, 0xFFF0, Op::RTT, Form::None);
    add(0xE350, 0xFFF0, Op::CONT, Form::None);
    add(0xE340, 0xFFF0, Op::BRK, Form::None);
    add(0xE330, 0xFFF0, Op::KIL, Form::None);
    add(0xE320, 0xFFF0, Op::RET, Form::None);
    add(0xE310, 0xFFF0, Op::LONGJMP, Form::None);
    add(0xE300, 0xFFF0, Op::EXIT, Form::None);
    add(0xE2F0, 0xFFF0, Op::SETLMEMBASE, Form::None);
    add(0xE2E0, 0xFFF0, Op::SETCRSPTR, Form::None);
    add(0xE2D0, 0xFFF0, Op::GETLMEMBASE, Form::None);
    add(0xE2C0, 0xFFF0, Op::GETCRSPTR, Form::None);
    for (auto [v, op] : {std::pair{0xE2B0u, Op::PCNT}, {0xE2A0u, Op::PBK}, {0xE290u, Op::SSY}, {0xE280u, Op::PLONGJMP},
                         {0xE270u, Op::PRET}, {0xE260u, Op::CAL}, {0xE250u, Op::BRX}, {0xE240u, Op::BRA}, {0xE220u, Op::JCAL},
                         {0xE210u, Op::JMP}, {0xE200u, Op::JMX}}) {
        add64(Top(v) | 0x20, Top(0xFFF0) | 0x20, op, Form::Cbuf);
        add64(Top(v), Top(0xFFF0) | 0x20, op, Form::None);
    }
    add(0xE230, 0xFFF0, Op::PEXIT, Form::None);
    // textures
    add(0xDF60, 0xFFF8, Op::TMML_B, Form::None);
    add(0xDF58, 0xFFF8, Op::TMML, Form::None);
    add(0xDF50, 0xFFF8, Op::TXQ_B, Form::None);
    add(0xDF48, 0xFFF8, Op::TXQ, Form::None);
    add(0xDF40, 0xFFF8, Op::TXA, Form::None);
    add(0xDF00, 0xFF40, Op::TLD4S, Form::None);
    add(0xDEF8, 0xFFF8, Op::TLD4_B, Form::None);
    add(0xDEB8, 0xFFF8, Op::TEX_B, Form::None);
    add(0xDE78, 0xFFFC, Op::TXD_B, Form::None);
    add(0xDE38, 0xFFFC, Op::TXD, Form::None);
    add(0xDD38, 0xFF38, Op::TLD_B, Form::None);
    add(0xDC38, 0xFF38, Op::TLD, Form::None);
    add(0xD200, 0xF600, Op::TLDS, Form::None);
    add(0xD000, 0xF600, Op::TEXS, Form::None);
    add(0xC838, 0xFC38, Op::TLD4, Form::None);
    add(0xC038, 0xFC38, Op::TEX, Form::None);
    std::stable_sort(t.begin(), t.end(), [](const Row& a, const Row& b) { return std::popcount(a.mask) > std::popcount(b.mask); });
    return t;
}

const std::vector<Row>& Table() {
    static const std::vector<Row> t = BuildTable();
    return t;
}

// Instructions without a guard predicate field (bits 19:16 belong to their operands).
bool Unpredicated(Op op) {
    switch (op) {
    case Op::SSY: case Op::PBK: case Op::PCNT: case Op::PRET: case Op::PLONGJMP: case Op::CAL: case Op::BPT: case Op::IDE:
    case Op::RAM: case Op::SAM: case Op::RTT: case Op::SETLMEMBASE: case Op::SETCRSPTR: case Op::GETLMEMBASE: case Op::GETCRSPTR:
        return true;
    default: return false;
    }
}

constexpr const char* kNames[] = {
    "INVALID",
    "FADD", "FADD32I", "FMUL", "FMUL32I", "FFMA", "FFMA32I", "FMNMX", "FSET", "FSETP", "FCMP", "FCHK", "FSWZADD", "MUFU", "RRO",
    "DADD", "DMUL", "DFMA", "DMNMX", "DSET", "DSETP",
    "HADD2", "HADD2_32I", "HMUL2", "HMUL2_32I", "HFMA2", "HFMA2_32I", "HSET2", "HSETP2",
    "F2F", "F2I", "I2F", "I2I",
    "IADD", "IADD3", "IADD32I", "IMUL", "IMUL32I", "IMAD", "IMAD32I", "IMADSP", "IMNMX", "ISCADD", "ISCADD32I", "ISET", "ISETP", "ICMP",
    "XMAD", "LEA", "LEA.HI", "SHL", "SHR", "SHF.L", "SHF.R", "LOP", "LOP32I", "LOP3", "BFE", "BFI", "POPC", "FLO", "PRMT", "SEL", "IDP", "VABSDIFF",
    "VABSDIFF4", "VADD", "VMAD", "VMNMX", "VSET", "VSETP", "VSHL", "VSHR",
    "MOV", "MOV32I", "S2R", "CS2R", "P2R", "R2P", "CSET", "CSETP", "PSET", "PSETP", "VOTE", "SHFL", "LEPC", "R2B", "B2R",
    "ALD", "AST", "IPA", "AL2P", "LDC", "LD", "ST", "LDG", "STG", "LDL", "STL", "LDS", "STS", "ATOM", "ATOM.CAS", "ATOMS", "ATOMS.CAS", "RED",
    "SULD", "SUST", "SURED", "SUATOM", "CCTL", "CCTLL", "CCTLT", "ISBERD", "PIXLD", "OUT", "MEMBAR", "STP",
    "TEX", "TEX.B", "TEXS", "TLD", "TLD.B", "TLDS", "TLD4", "TLD4.B", "TLD4S", "TXQ", "TXQ.B", "TXD", "TXD.B", "TMML", "TMML.B", "TXA",
    "BRA", "BRX", "JMP", "JMX", "CAL", "JCAL", "RET", "EXIT", "KIL", "SSY", "SYNC", "PBK", "BRK", "PCNT", "CONT", "PRET", "PLONGJMP", "LONGJMP",
    "PEXIT", "BPT", "NOP", "DEPBAR", "BAR", "IDE", "RAM", "SAM", "RTT", "SETCRSPTR", "GETCRSPTR", "SETLMEMBASE", "GETLMEMBASE",
};
static_assert(sizeof(kNames) / sizeof(kNames[0]) == static_cast<size_t>(Op::Count), "one name per Op");

} // namespace

const char* OpName(Op op) { return static_cast<size_t>(op) < static_cast<size_t>(Op::Count) ? kNames[static_cast<size_t>(op)] : "?"; }

Insn Decode(u64 raw) {
    Insn i;
    i.raw = raw;
    for (const Row& r : Table())
        if ((raw & r.mask) == r.value) {
            i.op = r.op;
            i.form = r.form;
            break;
        }
    if (i.op == Op::Invalid) return i;
    if (!Unpredicated(i.op)) {
        i.pred = static_cast<u8>(i.Bits(16, 3));
        i.pred_not = i.Bit(19);
    }
    i.rd = static_cast<u8>(i.Bits(0, 8));
    i.ra = static_cast<u8>(i.Bits(8, 8));
    switch (i.form) {
    case Form::Reg:
        i.rb = static_cast<u8>(i.Bits(20, 8));
        i.rc = static_cast<u8>(i.Bits(39, 8));
        break;
    case Form::Cbuf:
        i.cbuf_index = static_cast<u8>(i.Bits(34, 5));
        i.cbuf_offset = i.Bits(20, 14) * 4;
        i.rc = static_cast<u8>(i.Bits(39, 8));
        break;
    case Form::RegCbuf:
        i.rb = static_cast<u8>(i.Bits(39, 8));
        i.cbuf_index = static_cast<u8>(i.Bits(34, 5));
        i.cbuf_offset = i.Bits(20, 14) * 4;
        break;
    case Form::Imm: {
        const u32 v = i.Bits(20, 19) | (i.Bit(56) << 19);
        i.imm = (v & 0x80000) ? (v | 0xFFF00000u) : v; // 20-bit two's complement
        i.rc = static_cast<u8>(i.Bits(39, 8));
        break;
    }
    case Form::Imm32: i.imm = i.Bits(20, 32); break;
    case Form::None: break;
    }
    // branch-style targets: signed 24 bits (43:20), relative to the next instruction
    switch (i.op) {
    case Op::BRA: case Op::BRX: case Op::SSY: case Op::PBK: case Op::PCNT: case Op::CAL: case Op::PRET: case Op::PLONGJMP:
        if (i.form == Form::None) i.branch = static_cast<i32>(i.Bits(20, 24) << 8) >> 8;
        else { i.cbuf_index = static_cast<u8>(i.Bits(36, 5)); i.cbuf_offset = static_cast<u32>(static_cast<i32>(i.Bits(20, 16) << 16) >> 16); }
        break;
    default: break;
    }
    return i;
}

} // namespace nexus::gpu::shader
