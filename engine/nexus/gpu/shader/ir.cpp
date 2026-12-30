// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader IR: names and text form. Original NEXUS code.
#include "gpu/shader/ir.h"

#include <cstdio>

namespace nexus::gpu::shader::ir {

const char* OpcodeName(Opcode op) {
    switch (op) {
#define N(x) case Opcode::x: return #x;
    N(Imm) N(GetReg) N(SetReg) N(GetPred) N(SetPred) N(GetCbuf) N(GetInput) N(EmitVertex) N(EndPrimitive) N(Barrier) N(SetOutput) N(FAdd) N(FMul) N(FFma) N(FMin) N(FMax) N(FNeg) N(FAbs)
    N(FSaturate) N(FRcp) N(FRsq) N(FLog2) N(FSqrt) N(FSin) N(FCos) N(FExp2) N(FCmp) N(IAdd) N(INeg) N(And) N(Or) N(Xor) N(Not) N(Shl) N(ShrU) N(ShrS)
    N(ICmp) N(IMul) N(Popc) N(FindMsb) N(CvtSToF) N(CvtUToF) N(CvtFToS) N(CvtFToU) N(FRound) N(BitcastToF32) N(BitcastToU32) N(Select) N(LAnd) N(LOr) N(LXor) N(LNot) N(Ballot) N(Shuffle) N(HalfToF32) N(F32ToHalf) N(FDeriv) N(IMulHi) N(Wide) N(WideCmp) N(StageLoad) N(StageStore) N(LoadLocal) N(StoreLocal) N(ImageParam) N(GetSpecial) N(GlobalLoad) N(GlobalStore) N(GlobalAtomic) N(LoadShared) N(StoreShared) N(SharedAtomic) N(MemoryBarrier) N(Vote) N(Tex) N(TexComp)
#undef N
    }
    return "?";
}

std::string Dump(const Program& p) {
    static const char* types[] = {"void", "u1", "u32", "f32", "v4"};
    static const char* ends[] = {"fallthrough", "jump", "condjump", "exit", "condexit", "kill", "condkill"};
    std::string out;
    char line[160];
    for (const Block& b : p.blocks) {
        std::snprintf(line, sizeof line, "block 0x%x:\n", b.begin);
        out += line;
        for (u32 id : b.code) {
            const Inst& in = p.insts[id];
            int n = std::snprintf(line, sizeof line, "  %%%u = %s.%s", id, OpcodeName(in.op), types[static_cast<int>(in.type)]);
            for (u8 k = 0; k < in.nargs; ++k) n += std::snprintf(line + n, sizeof line - n, " %%%u", in.args[k]);
            if (in.op == Opcode::Imm || in.op == Opcode::GetReg || in.op == Opcode::SetReg || in.op == Opcode::GetPred ||
                in.op == Opcode::SetPred || in.op == Opcode::GetCbuf || in.op == Opcode::GetInput || in.op == Opcode::SetOutput || in.op == Opcode::FCmp || in.op == Opcode::ICmp || in.op == Opcode::FindMsb || in.op == Opcode::FRound || in.op == Opcode::Wide || in.op == Opcode::WideCmp)
                n += std::snprintf(line + n, sizeof line - n, in.op == Opcode::GetInput ? " #0x%x mode %u" : " #0x%x", in.imm, in.aux);
            out += line;
            out += '\n';
        }
        std::snprintf(line, sizeof line, "  end %s target 0x%x next 0x%x cond %%%u\n", ends[static_cast<int>(b.end)], b.target, b.fallthrough, b.cond);
        out += line;
    }
    for (const auto& u : p.unsupported) out += "unsupported: " + u.what + "\n";
    for (const auto& n : p.notes) out += "note: " + n + "\n";
    return out;
}

} // namespace nexus::gpu::shader::ir
