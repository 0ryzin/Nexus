// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler IR: names, validation, printing, condition table.
#include "jit/ir.h"

#include <cstdio>

namespace nexus::jit {

namespace {
bool CondFromNzcv(unsigned cond, unsigned nzcv) {
    const bool n = nzcv & 8, z = nzcv & 4, c = nzcv & 2, v = nzcv & 1;
    bool r;
    switch (cond >> 1) {
    case 0: r = z; break;
    case 1: r = c; break;
    case 2: r = n; break;
    case 3: r = v; break;
    case 4: r = c && !z; break;
    case 5: r = n == v; break;
    case 6: r = n == v && !z; break;
    default: r = true; break;
    }
    return (cond & 1) && cond != 15 ? !r : r;
}
struct TableInit {
    u16 t[16];
    TableInit() {
        for (unsigned c = 0; c < 16; ++c) {
            t[c] = 0;
            for (unsigned f = 0; f < 16; ++f) if (CondFromNzcv(c, f)) t[c] |= static_cast<u16>(1u << f);
        }
    }
};
const TableInit kInit;
} // namespace

const u16 kCondTable[16] = {kInit.t[0], kInit.t[1], kInit.t[2], kInit.t[3], kInit.t[4], kInit.t[5], kInit.t[6], kInit.t[7],
                            kInit.t[8], kInit.t[9], kInit.t[10], kInit.t[11], kInit.t[12], kInit.t[13], kInit.t[14], kInit.t[15]};

const char* OpcName(Opc o) {
    static const char* const n[] = {"guest_inst", "const", "get_x", "set_x", "get_sp", "set_sp", "get_nzcv", "set_nzcv", "set_pc", "get_v", "set_v",
                                    "add", "sub", "and", "or", "xor", "and_not", "not", "neg", "mul", "shl", "lshr", "ashr", "ror",
                                    "umulhi", "smulhi", "udiv", "sdiv", "sext8", "sext16", "sext32", "zext8", "zext16", "zext32",
                                    "add.f", "sub.f", "adc.f", "sbc.f", "logic.f", "nzcv", "clz", "byteswap", "crc32", "cond", "select", "load", "store", "store_excl", "load_pair", "second", "store_pair", "load_v", "store_v", "move_v", "atomic", "get_special", "set_excl", "clear_excl", "excl_holds", "get_field", "set_field", "get_s", "set_s", "fence", "simd", "simd_in", "simd_out", "skip_unless", "interp_if", "skip_end", "interp", "exit"};
    static_assert(sizeof n / sizeof *n == static_cast<size_t>(Opc::Exit) + 1);
    return n[static_cast<unsigned>(o)];
}

bool HasValue(Opc o) {
    switch (o) {
    case Opc::GuestInst: case Opc::SetX: case Opc::SetSP: case Opc::SetNZCV: case Opc::SetPC: case Opc::SetV:
    case Opc::Store: case Opc::StorePair: case Opc::LoadV: case Opc::StoreV: case Opc::MoveV: case Opc::SetExcl: case Opc::ClearExcl: case Opc::Fence: case Opc::Simd: case Opc::SimdIn:
    case Opc::SetField: case Opc::SetS: case Opc::SkipUnless: case Opc::InterpIf: case Opc::SkipEnd:
    case Opc::Interp: case Opc::Atomic: case Opc::Exit: return false;
    default: return true;
    }
}

bool HasSideEffects(Opc o) {
    switch (o) {
    case Opc::GuestInst: case Opc::SetX: case Opc::SetSP: case Opc::SetNZCV: case Opc::SetPC: case Opc::SetV:
    case Opc::Load: case Opc::Store: case Opc::StoreExcl: case Opc::LoadPair: case Opc::Second: case Opc::StorePair: case Opc::LoadV: case Opc::StoreV: case Opc::MoveV: case Opc::SetExcl: case Opc::ClearExcl: case Opc::Fence: case Opc::Simd: case Opc::SimdIn: case Opc::SimdOut:
    case Opc::SetField: case Opc::SetS: case Opc::SkipUnless: case Opc::InterpIf: case Opc::SkipEnd:
    case Opc::Interp: case Opc::Atomic: case Opc::Exit: return true;
    default: return false;
    }
}

bool MayStop(Opc o) {
    switch (o) {
    case Opc::Load: case Opc::Store: case Opc::StoreExcl: case Opc::LoadPair: case Opc::StorePair: case Opc::LoadV: case Opc::StoreV: case Opc::Interp: case Opc::Atomic: return true;
    default: return false;
    }
}
bool WritesMemory(Opc o) { return o == Opc::Store || o == Opc::StoreExcl || o == Opc::StorePair || o == Opc::StoreV || o == Opc::Atomic; }

int NumOperands(Opc o) {
    switch (o) {
    case Opc::GuestInst: case Opc::Const: case Opc::GetX: case Opc::GetSP: case Opc::GetNZCV: case Opc::GetV: case Opc::Interp: case Opc::Exit:
    case Opc::MoveV: case Opc::ClearExcl: case Opc::Fence: case Opc::GetSpecial: case Opc::Simd: case Opc::SimdOut: case Opc::GetField: case Opc::GetS: case Opc::SkipEnd: case Opc::Second: return 0;
    case Opc::SetX: case Opc::SetSP: case Opc::SetNZCV: case Opc::SetPC: case Opc::SetV: case Opc::Not: case Opc::Neg:
    case Opc::SExt8: case Opc::SExt16: case Opc::SExt32: case Opc::ZExt8: case Opc::ZExt16: case Opc::ZExt32:
    case Opc::LogicF: case Opc::Nzcv: case Opc::CondHolds: case Opc::Load: case Opc::LoadPair:
    case Opc::Clz: case Opc::ByteSwap: case Opc::LoadV: case Opc::StoreV: case Opc::ExclHolds: case Opc::SimdIn:
    case Opc::SetField: case Opc::SetS: case Opc::SkipUnless: case Opc::InterpIf: return 1;
    case Opc::AdcF: case Opc::SbcF: case Opc::Select: case Opc::StoreExcl: case Opc::StorePair: case Opc::Atomic: return 3;
    default: return 2;
    }
}

std::string Validate(const Block& b) {
    char t[160];
    if (b.code.empty() || b.code.back().op != Opc::Exit) return "block does not end with exit";
    if (b.guest_insts == 0) return "block covers no guest instruction"; // it could never make progress
    bool seen_inst = false;
    i64 region = -1;       // where the open passed-over part begins
    std::vector<bool> hidden(b.code.size(), false); // defined in one that has ended
    for (u32 i = 0; i < b.code.size(); ++i) {
        const Inst& x = b.code[i];
        if (x.op == Opc::GuestInst) seen_inst = true;
        if ((MayStop(x.op) || x.op == Opc::Simd || x.op == Opc::SimdIn || x.op == Opc::SimdOut || x.op == Opc::SkipUnless || x.op == Opc::InterpIf) && !seen_inst) {
            std::snprintf(t, sizeof t, "%u: %s before any guest_inst", i, OpcName(x.op));
            return t;
        }
        const u32 ops[3] = {x.a, x.b, x.c};
        for (int k = 0; k < NumOperands(x.op); ++k) {
            if (ops[k] >= i) { std::snprintf(t, sizeof t, "%u: %s uses %u, not defined before it", i, OpcName(x.op), ops[k]); return t; }
            if (!HasValue(b.code[ops[k]].op)) { std::snprintf(t, sizeof t, "%u: %s uses %u (%s), which has no value", i, OpcName(x.op), ops[k], OpcName(b.code[ops[k]].op)); return t; }
        }
        for (int k = 0; k < NumOperands(x.op); ++k)
            if (hidden[ops[k]]) { std::snprintf(t, sizeof t, "%u: %s uses %u, which may have been passed over", i, OpcName(x.op), ops[k]); return t; }
        if ((x.op == Opc::SkipUnless || x.op == Opc::InterpIf) && region < 0) region = i;
        if (x.op == Opc::SkipEnd) {
            if (region < 0) { std::snprintf(t, sizeof t, "%u: skip_end without a beginning", i); return t; }
            for (u32 k = static_cast<u32>(region); k < i; ++k) hidden[k] = b.code[k].op != Opc::Const;
            region = -1;
        }
        if ((x.op == Opc::GuestInst || x.op == Opc::Exit) && region >= 0) { std::snprintf(t, sizeof t, "%u: %s inside a passed-over part", i, OpcName(x.op)); return t; }
        if (((x.op == Opc::GetS || x.op == Opc::SetS) && x.aux > 127) || ((x.op == Opc::GetField || x.op == Opc::SetField) && x.aux >= kStateFields)) { std::snprintf(t, sizeof t, "%u: part of the state", i); return t; }
        if (x.op == Opc::Nzcv) {
            const Opc p = b.code[x.a].op;
            if (p != Opc::AddF && p != Opc::SubF && p != Opc::AdcF && p != Opc::SbcF && p != Opc::LogicF) {
                std::snprintf(t, sizeof t, "%u: nzcv of %s", i, OpcName(p));
                return t;
            }
        }
        if ((x.op == Opc::GetV || x.op == Opc::SetV) && (x.aux > 31 || x.imm > 1)) { std::snprintf(t, sizeof t, "%u: vector register", i); return t; }
        if ((x.op == Opc::SetX || x.op == Opc::GetX) && x.aux > 30) { std::snprintf(t, sizeof t, "%u: register %u", i, x.aux); return t; }
        if ((x.op == Opc::Load || x.op == Opc::Store || x.op == Opc::StoreExcl) && x.aux > 3) { std::snprintf(t, sizeof t, "%u: access size", i); return t; }
        if ((x.op == Opc::LoadV && x.aux > 33) || ((x.op == Opc::StoreV || x.op == Opc::MoveV) && x.aux > 31) || (x.op == Opc::MoveV && (x.imm < 32 || x.imm > 33))) { std::snprintf(t, sizeof t, "%u: 128-bit register", i); return t; }
        if (x.op == Opc::Second && (!i || b.code[i - 1].op != Opc::LoadPair)) { std::snprintf(t, sizeof t, "%u: second without its pair", i); return t; }
        if (x.op == Opc::LoadPair && (i + 1 >= b.code.size() || b.code[i + 1].op != Opc::Second)) { std::snprintf(t, sizeof t, "%u: a pair without its second", i); return t; }
        if ((x.op == Opc::LoadPair || x.op == Opc::StorePair) && x.aux != 2 && x.aux != 3) { std::snprintf(t, sizeof t, "%u: access size", i); return t; }
        if (HasValue(x.op) && x.ty == Ty::Void) { std::snprintf(t, sizeof t, "%u: %s has no type", i, OpcName(x.op)); return t; }
        if (x.op == Opc::Exit && i + 1 != b.code.size()) { std::snprintf(t, sizeof t, "%u: exit before the end", i); return t; }
        if ((x.op == Opc::UMulHi || x.op == Opc::SMulHi) && x.ty != Ty::I64) { std::snprintf(t, sizeof t, "%u: mulhi must be I64", i); return t; }
    }
    return "";
}

std::string Print(const Block& b) {
    static const char* const ty[] = {"", "i1", "i8", "i16", "i32", "i64"};
    std::string s;
    char t[160];
    std::snprintf(t, sizeof t, "block 0x%llx (%u guest instructions, %u interpreted)\n", (unsigned long long)b.pc, b.guest_insts, b.interp_fallbacks);
    s += t;
    for (u32 i = 0; i < b.code.size(); ++i) {
        const Inst& x = b.code[i];
        if (x.op == Opc::GuestInst) { std::snprintf(t, sizeof t, "  ; [%u] pc 0x%llx\n", x.aux, (unsigned long long)x.imm); s += t; continue; }
        int n = HasValue(x.op) ? std::snprintf(t, sizeof t, "  v%u:%s = %s", i, ty[static_cast<int>(x.ty)], OpcName(x.op))
                               : std::snprintf(t, sizeof t, "  %s", OpcName(x.op));
        const u32 ops[3] = {x.a, x.b, x.c};
        for (int k = 0; k < NumOperands(x.op); ++k) n += std::snprintf(t + n, sizeof t - n, " v%u", ops[k]);
        if (x.op == Opc::Const) n += std::snprintf(t + n, sizeof t - n, " 0x%llx", (unsigned long long)x.imm);
        if (x.op == Opc::GetX || x.op == Opc::SetX) n += std::snprintf(t + n, sizeof t - n, " x%u", x.aux);
        if (x.op == Opc::CondHolds) n += std::snprintf(t + n, sizeof t - n, " cond=%u", x.aux);
        if (x.op == Opc::Load || x.op == Opc::Store) n += std::snprintf(t + n, sizeof t - n, " size=%u", 1u << x.aux);
        s += t;
        s += "\n";
    }
    return s;
}

} // namespace nexus::jit
