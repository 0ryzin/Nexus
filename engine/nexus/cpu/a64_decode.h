// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS AArch64 (Armv8-A, A64) instruction decoder. Written from the Arm Architecture Reference
// Manual's encoding tables; original NEXUS code.
//
// Scope (Stage 2): the base integer instruction set and scalar floating point (half, single, double),
// with SIMD&FP loads and stores. Advanced SIMD (NEON), atomics beyond exclusives and system
// instructions beyond a few registers are classified as Unsupported (a valid encoding NEXUS does not
// execute yet) so they are reported, never silently skipped.
#pragma once
#include "common/types.h"

namespace nexus::cpu {

enum class Op : u8 {
    Undefined,    // an unallocated or reserved encoding
    Unsupported,  // a valid encoding outside the implemented scope (SIMD/FP, atomics, ...)
    PcRel,        // ADR, ADRP
    AddSubImm,    // ADD, ADDS, SUB, SUBS (immediate)
    LogicalImm,   // AND, ORR, EOR, ANDS (immediate)
    MoveWide,     // MOVN, MOVZ, MOVK
    Bitfield,     // SBFM, BFM, UBFM
    Extract,      // EXTR
    LogicalShift, // AND, BIC, ORR, ORN, EOR, EON, ANDS, BICS (shifted register)
    AddSubShift,  // ADD, ADDS, SUB, SUBS (shifted register)
    AddSubExt,    // ADD, ADDS, SUB, SUBS (extended register)
    AddSubCarry,  // ADC, ADCS, SBC, SBCS
    CondCompare,  // CCMN, CCMP (register and immediate)
    CondSelect,   // CSEL, CSINC, CSINV, CSNEG
    DataProc1,    // RBIT, REV16, REV32, REV, CLZ, CLS
    DataProc2,    // UDIV, SDIV, LSLV, LSRV, ASRV, RORV
    DataProc3,    // MADD, MSUB, SMADDL, SMSUBL, SMULH, UMADDL, UMSUBL, UMULH
    Branch,       // B, BL
    BranchCond,   // B.cond
    CompareBranch,// CBZ, CBNZ
    TestBranch,   // TBZ, TBNZ
    BranchReg,    // BR, BLR, RET
    Svc,          // SVC #imm16
    Brk,          // BRK #imm16
    Hint,         // NOP and the other hints (all execute as no-ops here)
    Barrier,      // DMB, DSB, ISB
    ClearExcl,    // CLREX
    Sys,          // SYS: the EL0-accessible cache maintenance operations (DC ZVA/CVAC/CVAU/CIVAC, IC IVAU)
    Mrs,          // MRS (a few registers)
    Msr,          // MSR register (a few registers)
    LoadLiteral,  // LDR (literal), LDRSW (literal), PRFM (literal)
    LoadStorePair,// STP, LDP, LDPSW, STNP, LDNP
    LoadStoreImm, // STR/LDR/STUR/LDUR families with an immediate offset (all index modes)
    LoadStoreReg, // STR/LDR with a register offset
    LoadStoreExcl,// STXR, LDXR, STLXR, LDAXR, STLR, LDAR (single register)
    // scalar floating point (ftype selects half/single/double; see Inst::ftype)
    FpData1,      // FMOV, FABS, FNEG, FSQRT, FCVT, FRINT* (one source)
    FpCompare,    // FCMP, FCMPE (register or zero)
    FpImm,        // FMOV (immediate)
    FpCondCmp,    // FCCMP, FCCMPE
    FpData2,      // FMUL, FDIV, FADD, FSUB, FMAX, FMIN, FMAXNM, FMINNM, FNMUL
    FpCondSel,    // FCSEL
    FpData3,      // FMADD, FMSUB, FNMADD, FNMSUB
    FpConv,       // FCVT[NPMZA][SU], SCVTF, UCVTF (integer and fixed-point), FMOV general <-> FP
    // Armv8.1 to 8.5, which the Switch 2's processor (Cortex-A78C) has and the Switch's does not
    Atomic,       // LDADD, LDCLR, LDEOR, LDSET, LDSMAX, LDSMIN, LDUMAX, LDUMIN (opc 0-7), SWP (8)
    CompareSwap,  // CAS; sub: CASP
    PointerAuth,  // PACIA ... AUTDZB, XPACI, XPACD (opc: the opcode field), PACGA (opc 64)
    FlagOp,       // RMIF (opc 0), SETF8 (1), SETF16 (2), CFINV (3), XAFLAG (4), AXFLAG (5)
    Simd,         // Advanced SIMD (NEON); Inst::vclass says which instruction group
    VecLdSt,      // LD1-LD4 / ST1-ST4 (multiple and single structure) and LD1R-LD4R; see DecodeSimdLdSt
};

// Advanced SIMD instruction groups, named as in the Arm ARM's encoding index. The interpreter reads
// the fields it needs (Q, U, size, opcode, ...) from Inst::raw; the decoder has already validated them.
enum class VClass : u8 {
    None,
    ThreeSame, Copy, ModImm, Permute, Extract, TableLookup,
    TwoRegMisc, AcrossLanes, ThreeDifferent, ShiftImm, IndexedElem,
    ThreeExtra, // SQRDMLAH, SQRDMLSH, SDOT, UDOT
    ScalarCopy, ScalarThreeSame, ScalarTwoRegMisc, ScalarPairwise, ScalarThreeDifferent,
    ScalarShiftImm, ScalarIndexed,
    LdStMulti, LdStSingle,
    CryptoAES, CryptoSHA3, CryptoSHA2, // Cryptography Extension (present on the Switch's Cortex-A57)
};

enum class Index : u8 { Offset, PostIndex, PreIndex };

// Everything the interpreter needs, extracted once. Fields not used by an Op are zero.
struct Inst {
    Op op = Op::Undefined;
    u32 raw = 0;
    bool sf = false;       // 64-bit operation
    u8 opc = 0;            // meaning depends on op (see a64_decode.cpp)
    bool set_flags = false;
    bool sub = false;      // subtract / invert-flavoured variant
    u8 rd = 0, rn = 0, rm = 0, ra = 0, rt2 = 0;
    u8 cond = 0;
    u8 shift = 0;          // 0 LSL, 1 LSR, 2 ASR, 3 ROR; or the extend option for AddSubExt/LoadStoreReg
    u8 amount = 0;         // shift amount / immr / bit position / extend shift
    u8 imms = 0;
    bool n = false;        // the N bit of bitmask immediates, or the "invert" bit of logical shift
    i64 imm = 0;           // immediate or branch/offset (already scaled to bytes)
    u64 wmask = 0, tmask = 0; // bitmask immediate and bitfield masks
    u8 size = 0;           // load/store: log2 of the access size in bytes
    bool load = false;
    bool ordered = false;  // LDAPUR and STLUR: acquire, release
    bool sign_extend = false; // a signed load
    bool to_64 = false;    // a signed load that sign-extends into a 64-bit register
    Index index = Index::Offset;
    bool vec = false;      // a load/store whose register is a SIMD&FP register (size: log2 bytes, 0..4)
    u8 ftype = 0;          // scalar FP: 0 single, 1 double, 3 half (2: the FMOV Vd.D[1] forms)
    VClass vclass = VClass::None; // Op::Simd: which group
    u8 fbits = 0;          // FpConv fixed-point: number of fraction bits (0 for integer conversions)
    bool a78c = false;     // an instruction (or field) the Switch's Cortex-A57 lacks and the Switch 2's Cortex-A78C, or a later one, has
    const char* name = "";  // the canonical mnemonic family, for diagnostics and decoder tests
};

// Advanced SIMD decoding (a64_decode_simd.cpp): called for every word in the SIMD&FP space that is
// not scalar floating point.
Inst DecodeSimd(u32 word);
// Advanced SIMD load/store structures (called from the load/store decoder).
// Inst fields: opc = number of structure elements (1-4) for single structure, number of registers for
// multiple; imms = interleave factor (multiple structures); size = log2 element bytes; amount = element
// index (single structure); sub = load-and-replicate; n = single structure form; load; index/rm = post-index.
Inst DecodeSimdLdSt(u32 word);

// The SIMD instructions among those of Inst::a78c: half precision (FEAT_FP16),
// FEAT_RDM, FEAT_DotProd. The recompilers leave these to the interpreter.
inline bool IsNewSimd(const Inst& i) {
    if (i.op != Op::Simd) return false;
    const u32 opcode = i.raw >> 12 & 15;
    return i.ftype == 3 || i.vclass == VClass::ThreeExtra ||
           ((i.vclass == VClass::IndexedElem || i.vclass == VClass::ScalarIndexed) && (opcode == 14 || ((opcode == 13 || opcode == 15) && (i.raw >> 29 & 1))));
}

// Decode one 32-bit instruction word. Never fails: unallocated encodings give Op::Undefined.
Inst Decode(u32 word);

// DecodeBitMasks from the Arm ARM (AArch64.DecodeBitMasks): the wmask/tmask of a bitmask immediate
// or bitfield instruction. Returns false for a reserved combination.
bool DecodeBitMasks(bool n, u8 imms, u8 immr, bool immediate, unsigned datasize, u64& wmask, u64& tmask);

} // namespace nexus::cpu
