// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader IR interpreter (see ir_interp.h). Original NEXUS code.
#include "gpu/shader/ir_interp.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <limits>
#include <unordered_map>
#include <vector>

namespace nexus::gpu::shader::ir {
namespace {
template <typename T>
T Saturated(double x) { // towards zero; NaN gives 0
    if (std::isnan(x)) return 0;
    const double t = std::trunc(x), limit = std::ldexp(1.0, std::numeric_limits<T>::digits);
    if (t >= limit) return std::numeric_limits<T>::max();
    if (t <= static_cast<double>(std::numeric_limits<T>::min())) return std::numeric_limits<T>::min();
    return static_cast<T>(t);
}
u64 EvalWide(const Inst& in, const std::vector<u32>& v) {
    const auto w = [&](u32 k) { return u64{v[in.args[2 * k + 1]]} << 32 | v[in.args[2 * k]]; };
    const auto d = [&](u32 k) { return std::bit_cast<double>(w(k)); };
    const auto bits = [](double x) { return std::bit_cast<u64>(x); };
    const u32 one = v[in.args[0]];
    switch (static_cast<WideOp>(in.imm)) {
    case W_FAdd: return bits(d(0) + d(1));
    case W_FMul: return bits(d(0) * d(1));
    case W_FFma: return bits(std::fma(d(0), d(1), d(2)));
    case W_FMin: case W_FMax: {
        const double x = d(0), y = d(1);
        return bits(std::isnan(x) ? y : std::isnan(y) ? x : (in.imm == W_FMin ? y < x : x < y) ? y : x);
    }
    case W_FRound0: return bits(std::nearbyint(d(0)));
    case W_FRound1: return bits(std::floor(d(0)));
    case W_FRound2: return bits(std::ceil(d(0)));
    case W_FRound3: return bits(std::trunc(d(0)));
    case W_F32ToF64: return bits(std::bit_cast<float>(one));
    case W_S32ToF64: return bits(static_cast<i32>(one));
    case W_U32ToF64: return bits(one);
    case W_S64ToF64: return bits(static_cast<double>(static_cast<i64>(w(0))));
    case W_U64ToF64: return bits(static_cast<double>(w(0)));
    case W_F64ToF32: return std::bit_cast<u32>(static_cast<float>(d(0)));
    case W_S64ToF32: return std::bit_cast<u32>(static_cast<float>(static_cast<i64>(w(0))));
    case W_U64ToF32: return std::bit_cast<u32>(static_cast<float>(w(0)));
    case W_F64ToS32: return static_cast<u32>(Saturated<i32>(d(0)));
    case W_F64ToU32: return Saturated<u32>(d(0));
    case W_F64ToS64: return static_cast<u64>(Saturated<i64>(d(0)));
    case W_F64ToU64: return Saturated<u64>(d(0));
    }
    return 0;
}
} // namespace


bool EvalFcmp(u32 cond, float a, float b) {
    if (std::isnan(a) || std::isnan(b)) return cond & 8;
    const u32 rel = a < b ? 1 : a == b ? 2 : 4;
    return cond & rel;
}

bool EvalIcmp(u32 cond, u32 a, u32 b) {
    const bool lt = (cond & kIcmpSigned) ? static_cast<i32>(a) < static_cast<i32>(b) : a < b;
    const u32 rel = lt ? 1 : a == b ? 2 : 4;
    return cond & rel;
}

// Clamp to [0, 1]; NaN becomes 0 and -0 becomes +0.
float EvalSaturate(float x) { return x > 0.0f ? (x < 1.0f ? x : 1.0f) : 0.0f; }

float HalfToFloat(u16 h) {
    const u32 sign = (h & 0x8000u) << 16, e = (h >> 10) & 0x1F, m = h & 0x3FF;
    if (e == 0x1F) return std::bit_cast<float>(sign | 0x7F800000u | (m << 13));
    if (e == 0) return std::bit_cast<float>(sign) + (sign ? -1.0f : 1.0f) * std::ldexp(static_cast<float>(m), -24);
    return std::bit_cast<float>(sign | ((e + 112) << 23) | (m << 13));
}

u32 FloatToHalf(float x) {
    const u32 b = std::bit_cast<u32>(x), sign = (b >> 16) & 0x8000u;
    if (std::isnan(x)) return sign | 0x7E00u;
    const float a = std::fabs(x);
    if (a >= 65520.0f) return sign | 0x7C00u; // rounds to infinity
    if (a < std::ldexp(1.0f, -14)) { // denormal half: units of 2^-24, ties to even
        return sign | static_cast<u32>(std::nearbyint(a * 16777216.0f));
    }
    int exp;
    const float frac = std::frexp(a, &exp); // a = frac * 2^exp, frac in [0.5, 1)
    const u32 m = static_cast<u32>(std::nearbyint(std::ldexp(frac, 11))); // 11 significant bits
    u32 e = static_cast<u32>(exp - 1 + 15);
    u32 mant = m;
    if (mant == 2048) { mant = 1024; ++e; }
    if (e >= 31) return sign | 0x7C00u;
    return sign | (e << 10) | (mant & 0x3FF);
}

static bool Denormal(u32 bits) { return (bits & 0x7F800000u) == 0 && (bits & 0x007FFFFFu) != 0; }
static bool AnyDenormalInput(const Inst& in, const std::vector<u32>& v) {
    for (u8 k = 0; k < in.nargs; ++k) if (Denormal(v[in.args[k]])) return true;
    return false;
}

// What an atomic writes; `c` is the value of a compare-and-swap (`b` its comparand).
static u32 EvalAtomic(u32 op, u32 old, u32 b, u32 c) {
    switch (op) {
    case AtomAdd: return old + b;
    case AtomSMin: return static_cast<i32>(old) < static_cast<i32>(b) ? old : b;
    case AtomUMin: return old < b ? old : b;
    case AtomSMax: return static_cast<i32>(old) > static_cast<i32>(b) ? old : b;
    case AtomUMax: return old > b ? old : b;
    case AtomAnd: return old & b;
    case AtomOr: return old | b;
    case AtomXor: return old ^ b;
    case AtomInc: return old >= b ? 0 : old + 1;
    case AtomDec: return old == 0 || old > b ? b : old - 1;
    case AtomFAdd: return std::bit_cast<u32>(std::bit_cast<float>(old) + std::bit_cast<float>(b));
    case AtomCas: return old == b ? c : old;
    default: return b; // exchange
    }
}

RunResult Run(const Program& p, ThreadState& s, u32 max_blocks, std::string* error) {
    if (!p.Translated()) return RunResult::NotTranslated;
    if (p.blocks.empty()) return RunResult::BadProgram;
    std::unordered_map<u32, size_t> index;
    for (size_t k = 0; k < p.blocks.size(); ++k) index[p.blocks[k].begin] = k;
    std::vector<u32> v(p.insts.size());
    std::vector<u8> t(p.insts.size(), Exact); // Unspec of each value
    std::unordered_map<u32, std::array<u32, 4>> v4; // texture results
    s.local.assign((p.local_bytes + 3) / 4, 0);
    s.shared.assign((p.shared_bytes + 3) / 4, 0);
    std::vector<u8> local_t(s.local.size(), Exact);
    std::vector<u8> shared_t(s.shared.size(), Exact);
    bool global_ok = true; // the last global access hit mapped memory
    std::unordered_map<u64, u8> global_t;
    bool global_all_bad = false;
    s.global_unspec.clear();
    s.global_all_unspec = false;
    auto publish = [&]() {
        for (auto [a, u] : global_t) if (u) s.global_unspec[a] = u;
        s.global_all_unspec = global_all_bad;
    };
    const bool ftz = s.flush_denormals;
    auto flush = [](u32 bits) { return (bits & 0x7F800000u) == 0 ? bits & 0x80000000u : bits; };
    auto f = [&](u32 id) { return std::bit_cast<float>(ftz ? flush(v[id]) : v[id]); };
    auto setf = [&](u32 id, float x) { const u32 b = std::bit_cast<u32>(x); v[id] = ftz ? flush(b) : b; };
    // the entry is the lowest block (programs start at their first instruction)
    size_t cur = 0;
    for (u32 step = 0; step < max_blocks; ++step) {
        const Block& b = p.blocks[cur];
        for (u32 id : b.code) {
            const Inst& in = p.insts[id];
            const u32 a0 = in.args[0], a1 = in.args[1], a2 = in.args[2];
            if (in.guarded && !v[in.args[in.nargs - 1]]) { // not done
                v[id] = 0;
                t[id] = t[in.args[in.nargs - 1]] ? static_cast<u8>(Arbitrary) : static_cast<u8>(Exact);
                if (t[in.args[in.nargs - 1]]) { publish(); return RunResult::Undecidable; }
                if (s.trace) s.trace(id, 0);
                continue;
            }
            switch (in.op) {
            case Opcode::Imm: v[id] = in.imm; break;
            case Opcode::GetReg: v[id] = in.imm == 255 ? 0 : s.r[in.imm]; break;
            case Opcode::SetReg: if (in.imm != 255) s.r[in.imm] = v[a0]; break;
            case Opcode::GetPred: v[id] = in.imm == 7 ? 1 : s.p[in.imm]; break;
            case Opcode::SetPred: if (in.imm != 7) s.p[in.imm] = v[a0]; break;
            case Opcode::GetCbuf: { // args[1]: added to the slot
                const u64 slot = u64{in.imm} + (in.nargs > 1 ? v[a1] : 0);
                v[id] = s.cbuf && slot < 18 && v[a0] < 0x10000 ? s.cbuf(static_cast<u32>(slot), v[a0] & ~3u) : 0;
                break;
            }
            case Opcode::GetInput:
                if (in.aux & InOutput) { // tessellation control: an output read back
                    if (in.nargs) { auto it = s.vertex_outputs.find((u64{v[a0]} << 32) | in.imm); v[id] = it == s.vertex_outputs.end() ? 0 : it->second; }
                    else { auto it = s.outputs.find(in.imm | kPatchKey); v[id] = it == s.outputs.end() ? 0 : it->second; }
                } else if (in.nargs) v[id] = s.vertex_input ? s.vertex_input(v[a0], in.imm) : 0;
                else v[id] = s.input ? s.input(in.imm | ((in.aux & InPatch) ? kPatchKey : 0u), in.aux) : 0;
                break;
            case Opcode::EmitVertex: s.emitted.push_back(s.outputs); break;
            case Opcode::MemoryBarrier: break;
            case Opcode::Ballot: v[id] = v[a0] ? 1 : 0; break; // (a group of one thread, lane 0)
            case Opcode::Shuffle: v[id] = v[a0]; break;
            case Opcode::Vote: v[id] = in.imm == 2 ? 1 : v[a0]; break; // a group of one thread
            case Opcode::EndPrimitive: s.cuts.push_back(s.emitted.size()); break;
            case Opcode::Barrier: break; // one invocation at a time: callers run the invocations of a patch themselves
            case Opcode::SetOutput:
                if (in.nargs - in.guarded > 1) s.vertex_outputs[(u64{v[a1]} << 32) | in.imm] = v[a0];
                else s.outputs[in.imm | ((in.aux & InPatch) ? kPatchKey : 0u)] = v[a0];
                break;
            case Opcode::FAdd: setf(id, f(a0) + f(a1)); break;
            case Opcode::FMul: setf(id, f(a0) * f(a1)); break;
            case Opcode::FFma: setf(id, std::fma(f(a0), f(a1), f(a2))); break;
            case Opcode::FMin: case Opcode::FMax: { // a NaN operand is ignored; written out, as C leaves the sign of zero open
                const float x = f(a0), y = f(a1);
                const bool mn = in.op == Opcode::FMin;
                setf(id, std::isnan(x) ? y : std::isnan(y) ? x : (mn ? (y < x) : (x < y)) ? y : x);
                break;
            }
            case Opcode::FNeg: v[id] = v[a0] ^ 0x80000000u; break;
            case Opcode::FAbs: v[id] = v[a0] & 0x7FFFFFFFu; break;
            case Opcode::FSaturate: setf(id, EvalSaturate(f(a0))); break;
            case Opcode::FRcp: setf(id, 1.0f / f(a0)); break;
            case Opcode::FRsq: setf(id, 1.0f / std::sqrt(f(a0))); break;
            case Opcode::FLog2: setf(id, std::log2(f(a0))); break;
            case Opcode::FSqrt: setf(id, std::sqrt(f(a0))); break;
            case Opcode::FSin: setf(id, std::sin(f(a0))); break;
            case Opcode::FCos: setf(id, std::cos(f(a0))); break;
            case Opcode::FExp2: setf(id, std::exp2(f(a0))); break;
            case Opcode::FCmp: v[id] = EvalFcmp(in.imm, f(a0), f(a1)); break;
            case Opcode::IAdd: v[id] = v[a0] + v[a1]; break;
            case Opcode::INeg: v[id] = 0u - v[a0]; break;
            case Opcode::And: v[id] = v[a0] & v[a1]; break;
            case Opcode::Or: v[id] = v[a0] | v[a1]; break;
            case Opcode::Xor: v[id] = v[a0] ^ v[a1]; break;
            case Opcode::Not: v[id] = ~v[a0]; break;
            case Opcode::Shl: v[id] = v[a1] >= 32 ? 0 : v[a0] << v[a1]; break;
            case Opcode::ShrU: v[id] = v[a1] >= 32 ? 0 : v[a0] >> v[a1]; break;
            case Opcode::ShrS: v[id] = static_cast<u32>(static_cast<i32>(v[a0]) >> (v[a1] >= 32 ? 31 : v[a1])); break;
            case Opcode::ICmp: v[id] = EvalIcmp(in.imm, v[a0], v[a1]); break;
            case Opcode::IMul: v[id] = v[a0] * v[a1]; break;
            case Opcode::Popc: v[id] = static_cast<u32>(std::popcount(v[a0])); break;
            case Opcode::FindMsb: {
                const u32 x = (in.imm && static_cast<i32>(v[a0]) < 0) ? ~v[a0] : v[a0];
                v[id] = x ? 31u - static_cast<u32>(std::countl_zero(x)) : 0xFFFFFFFFu;
                break;
            }
            case Opcode::CvtSToF: setf(id, static_cast<float>(static_cast<i32>(v[a0]))); break;
            case Opcode::CvtUToF: setf(id, static_cast<float>(v[a0])); break;
            case Opcode::CvtFToS: {
                const float x = f(a0);
                v[id] = std::isnan(x) ? 0u : x >= 2147483648.0f ? 0x7FFFFFFFu : x < -2147483648.0f ? 0x80000000u : static_cast<u32>(static_cast<i32>(x));
                break;
            }
            case Opcode::CvtFToU: {
                const float x = f(a0);
                v[id] = std::isnan(x) || x <= -1.0f ? 0u : x >= 4294967296.0f ? 0xFFFFFFFFu : x < 0.0f ? 0u : static_cast<u32>(x);
                break;
            }
            case Opcode::FRound: {
                const float x = f(a0);
                setf(id, in.imm == 0 ? std::nearbyint(x) : in.imm == 1 ? std::floor(x) : in.imm == 2 ? std::ceil(x) : std::trunc(x));
                break;
            }
            case Opcode::BitcastToF32: case Opcode::BitcastToU32: v[id] = v[a0]; break;
            case Opcode::Select: v[id] = v[a0] ? v[a1] : v[a2]; break;
            case Opcode::LAnd: v[id] = v[a0] && v[a1]; break;
            case Opcode::LOr: v[id] = v[a0] || v[a1]; break;
            case Opcode::LXor: v[id] = (v[a0] != 0) != (v[a1] != 0); break;
            case Opcode::LNot: v[id] = !v[a0]; break;
            case Opcode::HalfToF32: setf(id, HalfToFloat(static_cast<u16>(in.imm ? v[a0] >> 16 : v[a0]))); break;
            case Opcode::F32ToHalf: v[id] = FloatToHalf(f(a0)); break;
            case Opcode::FDeriv: v[id] = 0; break; // one thread has no neighbours: not defined (below)
            case Opcode::IMulHi:
                v[id] = in.imm ? static_cast<u32>(static_cast<u64>(static_cast<i64>(static_cast<i32>(v[a0])) * static_cast<i32>(v[a1])) >> 32)
                               : static_cast<u32>((static_cast<u64>(v[a0]) * v[a1]) >> 32);
                break;
            case Opcode::Wide: { const u64 r = EvalWide(in, v); v[id] = static_cast<u32>(in.aux ? r >> 32 : r); break; }
            case Opcode::WideCmp: {
                const double x = std::bit_cast<double>(u64{v[in.args[1]]} << 32 | v[in.args[0]]), y = std::bit_cast<double>(u64{v[in.args[3]]} << 32 | v[in.args[2]]);
                v[id] = std::isunordered(x, y) ? in.imm >> 3 & 1 : ((in.imm & 1) && x < y) || ((in.imm & 2) && x == y) || ((in.imm & 4) && x > y);
                break;
            }
            case Opcode::LoadLocal: { const u32 w = v[a0] >> 2; v[id] = w < s.local.size() ? s.local[w] : 0; break; }
            case Opcode::LoadShared: { const u32 w = v[a0] >> 2; v[id] = w < s.shared.size() ? s.shared[w] : 0; break; }
            case Opcode::StoreShared: { const u32 w = v[a0] >> 2; if (w < s.shared.size()) s.shared[w] = v[a1]; break; }
            case Opcode::SharedAtomic: {
                const u32 w = v[a0] >> 2;
                const u32 old = w < s.shared.size() ? s.shared[w] : 0, b = v[a1];
                const u32 nv = EvalAtomic(in.imm, old, b, v[in.args[2]]);
                if (w < s.shared.size()) s.shared[w] = nv;
                v[id] = old;
                break;
            }
            case Opcode::StoreLocal: { const u32 w = v[a0] >> 2; if (w < s.local.size()) s.local[w] = v[a1]; break; }
            case Opcode::ImageParam: v[id] = s.image ? s.image(in.imm >> 4, in.imm & 15) : 0; break;
            case Opcode::GetSpecial: v[id] = s.special ? s.special(in.imm) : 0; break;
            case Opcode::GlobalLoad: case Opcode::GlobalStore: case Opcode::GlobalAtomic: {
                const u64 addr = ((u64{v[a1]} << 32) | v[a0]) & ~u64{3};
                u32 old = 0;
                const bool mapped = s.global_read && s.global_read(addr, old);
                global_ok = mapped;
                if (in.op == Opcode::GlobalLoad) { v[id] = old; break; }
                u32 nv = v[in.args[2]];
                if (in.op == Opcode::GlobalAtomic) {
                    nv = EvalAtomic(in.imm, old, nv, v[in.args[3]]);
                    v[id] = old;
                }
                if (mapped && s.global_write) s.global_write(addr, nv);
                break;
            }
            case Opcode::Tex: {
                u32 args[9] = {};
                for (u8 k = 0; k < in.nargs; ++k) args[k] = v[in.args[k]];
                if (const ir::TexInfo& t = p.tex.at(in.imm); t.count) { // an array: the element whose handle this is
                    ir::TexInfo one = t;
                    one.count = 0;
                    for (u32 k = 0; k < t.count && !one.count; ++k) {
                        const ir::HandleExpr& x = p.handle_exprs.at((t.handle & ~kHandleExpr) + k);
                        u32 w = x.constant;
                        for (const auto& term : x.terms) {
                            const u32 c = (s.cbuf ? s.cbuf(term.slot, term.offset) : 0) & term.mask;
                            w |= term.shift >= 0 ? c << term.shift : c >> -term.shift;
                        }
                        if (w == args[t.select_arg]) { one.handle = t.handle + k; one.count = 1; }
                    }
                    v4[id] = one.count && s.texture ? s.texture(one, args) : std::array<u32, 4>{};
                    break;
                }
                v4[id] = s.texture ? s.texture(p.tex.at(in.imm), args) : std::array<u32, 4>{};
                break;
            }
            case Opcode::TexComp: v[id] = v4.at(a0)[in.imm & 3]; break;
            }
            // what the IR defines about the result
            u8 worst = Exact;
            for (u8 k = 0; k < in.nargs; ++k) worst = std::max(worst, t[in.args[k]]);
            const bool nan = in.type == Type::F32 && (v[id] & 0x7FFFFFFFu) > 0x7F800000u;
            switch (in.op) {
            case Opcode::Imm: t[id] = Exact; break;
            case Opcode::GetReg: t[id] = in.imm == 255 ? static_cast<u8>(Exact) : s.r_unspec[in.imm]; break;
            case Opcode::GetPred: t[id] = in.imm == 7 ? static_cast<u8>(Exact) : s.p_unspec[in.imm]; break;
            case Opcode::SetReg: if (in.imm != 255) s.r_unspec[in.imm] = t[a0]; break;
            case Opcode::SetPred: if (in.imm != 7) s.p_unspec[in.imm] = t[a0]; break;
            case Opcode::GetInput: {
                const u32 key = in.imm | ((in.aux & InPatch) ? kPatchKey : 0u);
                auto it = s.in_unspec.find(key);
                if (in.nargs) { // per vertex: the same for every vertex (callers set it by address)
                    t[id] = t[a0] ? static_cast<u8>(Arbitrary) : it == s.in_unspec.end() ? static_cast<u8>(Exact) : it->second;
                    break;
                }
                t[id] = it == s.in_unspec.end() ? static_cast<u8>(Exact) : it->second;
                break;
            }
            case Opcode::SetOutput: s.out_unspec[in.imm | ((in.aux & InPatch) ? kPatchKey : 0u)] = std::max(t[a0], in.nargs - in.guarded > 1 ? t[a1] : static_cast<u8>(Exact)); break;
            case Opcode::GetCbuf: t[id] = worst ? Arbitrary : Exact; break;
            case Opcode::FAdd: case Opcode::FMul: case Opcode::FFma: case Opcode::FRcp: case Opcode::FRsq: case Opcode::FLog2:
            case Opcode::FSqrt: case Opcode::FMin: case Opcode::FMax: case Opcode::FRound: case Opcode::CvtSToF: case Opcode::CvtUToF:
            case Opcode::FSin: case Opcode::FCos: case Opcode::FExp2:
                // a NaN operand gives a NaN (min/max: the other operand); arbitrary bits stay arbitrary
                t[id] = worst == Arbitrary ? Arbitrary : nan ? AnyNaN : Exact;
                // min/max of +0 and -0: which zero is not specified (SPIR-V NMin/NMax)
                if (in.op == Opcode::FFma && s.fma_unspecified) t[id] = Arbitrary;
                if (s.approx_unspecified && (in.op == Opcode::FRcp || in.op == Opcode::FRsq || in.op == Opcode::FLog2 || in.op == Opcode::FSqrt ||
                                             in.op == Opcode::FSin || in.op == Opcode::FCos || in.op == Opcode::FExp2))
                    t[id] = Arbitrary;
                if ((in.op == Opcode::FMin || in.op == Opcode::FMax) && s.minmax_zero_sign_unspecified && (v[id] & 0x7FFFFFFFu) == 0)
                    t[id] = Arbitrary;
                if (s.denormals_unspecified && in.op != Opcode::CvtSToF && in.op != Opcode::CvtUToF && (Denormal(v[id]) || AnyDenormalInput(in, v)))
                    t[id] = Arbitrary; // (integer-to-float conversions read integers)
                if ((in.op == Opcode::FMin || in.op == Opcode::FMax) && f(a0) == 0.0f && f(a1) == 0.0f &&
                    std::signbit(f(a0)) != std::signbit(f(a1)))
                    t[id] = Arbitrary;
                break;
            case Opcode::FSaturate: case Opcode::FCmp: case Opcode::CvtFToS: case Opcode::CvtFToU: // NaN gives a defined result
                t[id] = worst == Arbitrary ? Arbitrary : Exact; // NaN: 0 / unordered
                if (s.denormals_unspecified && AnyDenormalInput(in, v)) t[id] = Arbitrary;
                break;
            case Opcode::Wide: case Opcode::WideCmp: {
                const u32 op = in.op == Opcode::Wide ? in.imm : ~0u;
                const auto high = [&](u32 k) { return v[in.args[k]] & 0x7FFFFFFFu; };
                bool open = worst == Arbitrary; // undefined words, and the words of a NaN (which NaN is not specified)
                const bool from_double = op == ~0u || op <= W_FRound3 || op == W_F64ToF32 || op >= W_F64ToS32;
                if (from_double && s.denormals_unspecified)
                    for (u32 k = 1; k < in.nargs; k += 2) open |= high(k) < 0x00100000u && (high(k) || v[in.args[k - 1]]);
                if (op == W_F32ToF64) open |= std::isnan(f(a0)) || (s.denormals_unspecified && Denormal(v[a0]));
                if (op <= W_FRound3) {
                    const u64 r = EvalWide(in, v);
                    const u32 h = static_cast<u32>(r >> 32) & 0x7FFFFFFFu;
                    open |= std::isnan(std::bit_cast<double>(r)) || (s.denormals_unspecified && h < 0x00100000u && r << 1);
                    open |= op == W_FFma && s.fma_unspecified;
                    open |= (op == W_FMin || op == W_FMax || s.minmax_zero_sign_unspecified) && r << 1 == 0; // (which zero: modules ask for signed zeros for 32-bit floats only)
                }
                if (op == W_F64ToF32) open |= std::isnan(std::bit_cast<float>(v[id])) || (s.denormals_unspecified && Denormal(v[id]));
                t[id] = open ? Arbitrary : Exact;
                break;
            }
            case Opcode::HalfToF32: { // a half denormal may be flushed by the device (GLSL leaves it open)
                const u32 h = in.imm ? v[a0] >> 16 : v[a0] & 0xFFFF;
                t[id] = worst ? Arbitrary : ((h & 0x7C00) == 0 && (h & 0x3FF) != 0) ? Arbitrary : (h & 0x7FFF) > 0x7C00 ? AnyNaN : Exact;
                break;
            }
            case Opcode::F32ToHalf: { // only exact conversions are defined bit for bit (GLSL leaves the rounding open)
                const float x = f(a0);
                t[id] = worst || std::isnan(x) || HalfToFloat(static_cast<u16>(v[id])) != x ? Arbitrary : Exact;
                break;
            }
            case Opcode::FDeriv: t[id] = Arbitrary; break;
            case Opcode::GlobalLoad: case Opcode::GlobalStore: case Opcode::GlobalAtomic: {
                // what the IR defines about memory: per word written in this run; an undefined address
                // may have written anywhere
                const u64 addr = ((u64{v[a1]} << 32) | v[a0]) & ~u64{3};
                const bool addr_bad = t[a0] || t[a1];
                u8 mem = global_all_bad ? static_cast<u8>(Arbitrary) : static_cast<u8>(Exact);
                if (auto it = global_t.find(addr); it != global_t.end()) mem = std::max(mem, it->second);
                if (in.op != Opcode::GlobalStore) t[id] = (addr_bad || !global_ok || mem) ? static_cast<u8>(Arbitrary) : static_cast<u8>(Exact);
                if (in.op != Opcode::GlobalLoad) {
                    if (addr_bad) global_all_bad = true;
                    else global_t[addr] = (in.op == Opcode::GlobalAtomic && (mem || t[in.args[2]])) || t[in.args[2]] ? static_cast<u8>(Arbitrary) : static_cast<u8>(Exact);
                }
                break;
            }
            case Opcode::LoadLocal: { const u32 w = v[a0] >> 2; t[id] = t[a0] ? static_cast<u8>(Arbitrary) : w < local_t.size() ? local_t[w] : static_cast<u8>(Exact); break; }
            case Opcode::StoreLocal: { // an undefined address may have written anywhere
                const u32 w = v[a0] >> 2;
                if (t[a0]) std::fill(local_t.begin(), local_t.end(), static_cast<u8>(Arbitrary));
                else if (w < local_t.size()) local_t[w] = t[a1];
                break;
            }
            case Opcode::LoadShared: { const u32 w = v[a0] >> 2; t[id] = t[a0] ? static_cast<u8>(Arbitrary) : w < shared_t.size() ? shared_t[w] : static_cast<u8>(Exact); break; }
            case Opcode::StoreShared: case Opcode::SharedAtomic: {
                const u32 w = v[a0] >> 2;
                if (in.op == Opcode::SharedAtomic) t[id] = t[a0] ? static_cast<u8>(Arbitrary) : w < shared_t.size() ? shared_t[w] : static_cast<u8>(Exact);
                if (t[a0]) std::fill(shared_t.begin(), shared_t.end(), static_cast<u8>(Arbitrary));
                else if (w < shared_t.size()) shared_t[w] = std::max(t[a1], in.op == Opcode::SharedAtomic ? shared_t[w] : static_cast<u8>(Exact));
                break;
            }
            case Opcode::FNeg: case Opcode::FAbs: case Opcode::BitcastToF32: case Opcode::BitcastToU32: t[id] = worst; break;
            case Opcode::Select: t[id] = t[a0] == Arbitrary ? static_cast<u8>(Arbitrary) : t[v[a0] ? a1 : a2]; break;
            default: t[id] = worst ? Arbitrary : Exact; break; // integer and logic operations use the bits
            }
            if (s.trace) s.trace(id, v[id]);
        }
        u32 next;
        using E = shader::Block::End;
        if (b.end == E::CondExit || b.end == E::CondKill || b.end == E::CondJump || b.end == E::Switch)
            if (t[b.cond] == Arbitrary) { publish(); return RunResult::Undecidable; }
        switch (b.end) {
        case E::Exit: publish(); return RunResult::Exit;
        case E::Kill: publish(); return RunResult::Kill;
        case E::CondExit: if (v[b.cond]) { publish(); return RunResult::Exit; } next = b.fallthrough; break;
        case E::CondKill: if (v[b.cond]) { publish(); return RunResult::Kill; } next = b.fallthrough; break;
        case E::Jump: next = b.target; break;
        case E::Switch: {
            auto c = std::find_if(b.cases.begin(), b.cases.end(), [&](const auto& k) { return k.first == v[b.cond]; });
            if (c == b.cases.end() && !b.has_fallthrough) { publish(); return RunResult::Exit; }
            next = c == b.cases.end() ? b.fallthrough : c->second;
            break;
        }
        case E::CondJump: next = v[b.cond] ? b.target : b.fallthrough; break;
        default: next = b.fallthrough; break;
        }
        auto it = index.find(next);
        if (it == index.end()) { if (error) *error = "no block at the jump target"; return RunResult::BadProgram; }
        cur = it->second;
    }
    return RunResult::StepLimit;
}

} // namespace nexus::gpu::shader::ir
