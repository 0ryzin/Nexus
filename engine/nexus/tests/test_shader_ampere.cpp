// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader compiler: Ampere (Switch 2) instructions. Every operation runs in the IR interpreter with random and
// awkward operands, through each place an operand can stand, and is compared with the operation written out in C++.
#include <bit>
#include <cmath>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <random>

#include "ampere_asm.h"
#include "gpu/shader_survey.h"
#include "gpu/shader/ampere.h"
#include "gpu/shader/ir_interp.h"
#include "gpu/shader/opt.h"
#include "gpu/shader/spirv.h"

using namespace nexus::gpu::shader;
using nexus::u8;
using namespace ampere_asm;
using nexus::i32;
using nexus::i64;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { if (++failures < 60) { std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } } while (0)

static std::mt19937 rng(20261224);
static u32 Any() {
    static const u32 odd[] = {0, 1, 2, 31, 32, 33, 0x7FFFFFFF, 0x80000000, 0xFFFFFFFF, 0xFFFF, 0x10000, 0xFFFFFFFE};
    return rng() % 3 ? rng() : odd[rng() % std::size(odd)];
}
static u32 AnyFloat() { return std::bit_cast<u32>(std::ldexp(static_cast<float>(static_cast<i32>(rng())) / 2147483648.0f, static_cast<int>(rng() % 20) - 10)); }
static float Fl(u32 v) { return std::bit_cast<float>(v); }
static u32 Bi(float v) { return std::bit_cast<u32>(v); }

struct Out { ir::Program p; ir::ThreadState s; bool ok = false; };
static CodeReader Reader(const std::vector<u64>& w) { return [w](u32 o, nexus::u64& v) { if (o / 8 >= w.size()) return false; v = w[o / 8]; return true; }; }
static void Emits(const ir::Program& p, const char* what) {
    const SpirvResult r = EmitSpirv(p, SpirvStage::Compute);
    CHECK(r.error.empty(), "%s: SPIR-V: %s", what, r.error.c_str());
    if (r.error.empty()) { const std::string e = CheckSpirvStructure(r.words); CHECK(e.empty(), "%s: SPIR-V structure: %s", what, e.c_str()); }
}
static Out Run(Asm a, const std::function<void(ir::ThreadState&)>& set, const char* what, u32 local = 0) {
    a << Exit();
    const auto w = a.Finish();
    Out o;
    const Cfg cfg = BuildAmpereCfg(Reader(w), static_cast<u32>(w.size() * 8));
    o.p = Translate(cfg, Reader(w), local);
    if (!o.p.Translated()) { CHECK(false, "%s: %s", what, o.p.unsupported[0].what.c_str()); return o; }
    o.s.cbuf = [](u32 slot, u32 offset) { return slot * 0x01000193u ^ offset * 0x9E3779B1u; };
    if (set) set(o.s);
    std::string e;
    o.ok = ir::Run(o.p, o.s, 100000, &e) == ir::RunResult::Exit;
    CHECK(o.ok, "%s: did not run to its end %s", what, e.c_str());
    return o;
}
static u32 CbufValue(u32 slot, u32 offset) { return slot * 0x01000193u ^ offset * 0x9E3779B1u; }

// An operand of each kind that holds a value (for constant buffers: whatever is there).
struct Operand { S s; u32 v; };
static Operand Make(int kind, u32 reg, u32 v) {
    switch (kind) {
    case 1: return {ur(reg), v};
    case 2: return {imm(v), v};
    case 3: { const u32 slot = rng() % 8, offset = (rng() % 0x400) * 4; return {cb(slot, offset), CbufValue(slot, offset)}; }
    default: return {r(reg), v};
    }
}
using Three = std::function<u32(u32, u32, u32)>;
// rd = op(a, b, c), with b or c in every place it can stand.
static void Check3(const char* name, const std::function<I(S, S, S)>& make, const Three& want, u32 (*value)() = Any, bool nan_ok = false) {
    for (int n = 0; n < 400; ++n) {
        const u32 a = value(), b = value(), c = value();
        const int kb = n % 7 < 4 ? n % 7 : 0, kc = n % 7 < 4 ? 0 : n % 7 - 3;
        const Operand ob = Make(kb, 2, b), oc = Make(kc, 4, c);
        Asm p;
        p << make(r(1), ob.s, oc.s);
        const Out o = Run(p, [&](ir::ThreadState& s) { s.r[1] = a; s.r[2] = b; s.r[4] = c; s.r[256 + 2] = b; s.r[256 + 4] = c; }, name);
        if (!o.ok) return;
        const u32 w = want(a, ob.v, oc.v), g = o.s.r[3];
        CHECK(g == w || (nan_ok && std::isnan(Fl(g)) && std::isnan(Fl(w))), "%s(%08x, %08x, %08x) forms %d %d: %08x, not %08x", name, a, ob.v, oc.v, kb, kc, g, w);
        if (n < 7) Emits(o.p, name);
    }
}
static void Check2(const char* name, const std::function<I(S, S)>& make, const std::function<u32(u32, u32)>& want, u32 (*value)() = Any) {
    for (int n = 0; n < 300; ++n) {
        const u32 a = value(), b = value();
        const Operand ob = Make(n % 4, 2, b);
        Asm p;
        p << make(r(1), ob.s);
        const Out o = Run(p, [&](ir::ThreadState& s) { s.r[1] = a; s.r[2] = b; s.r[256 + 2] = b; }, name);
        if (!o.ok) return;
        const u32 w = want(a, ob.v), g = o.s.r[3];
        CHECK(g == w || (value == AnyFloat && std::isnan(Fl(g)) && std::isnan(Fl(w))), "%s(%08x, %08x) form %d: %08x, not %08x", name, a, ob.v, n % 4, g, w);
        if (n < 4) Emits(o.p, name);
    }
}
static u64 Shift(u64 x, u32 n, u32 type, bool right, bool wrap) {
    const u32 bits = type < 2 ? 64 : 32;
    n = wrap ? n & (bits - 1) : std::min(n, bits);
    if (!right) return n >= 64 ? 0 : x << n;
    if (type == 0 || type == 2) return static_cast<u64>(static_cast<i64>(x) >> std::min(n, 63u));
    return n >= 64 ? 0 : x >> n;
}

int main() {
    // floats
    Check2("FADD", [](S a, S b) { return Fadd(3, a, b.k == S::Imm ? imm(b.v ^ 0x80000000u) : -b); }, [](u32 a, u32 b) { return Bi(Fl(a) - Fl(b)); }, AnyFloat); // (an immediate has no sign beside its own)
    Check3("FFMA", [](S a, S b, S c) { return Ffma(3, a, b, c); }, [](u32 a, u32 b, u32 c) { return Bi(std::fma(Fl(a), Fl(b), Fl(c))); }, AnyFloat);
    Check2("FMUL", [](S a, S b) { return Fmul(3, -a.Abs(), b); }, [](u32 a, u32 b) { return Bi(-std::fabs(Fl(a)) * Fl(b)); }, AnyFloat);
    Check2("FMNMX min", [](S a, S b) { return A2(0x09, 3, a, b).F(87, 3, PT); }, [](u32 a, u32 b) { return Bi(std::fmin(Fl(a), Fl(b))); }, AnyFloat);
    Check2("FMNMX max", [](S a, S b) { return A2(0x09, 3, a, b).F(87, 4, 15); }, [](u32 a, u32 b) { return Bi(std::fmax(Fl(a), Fl(b))); }, AnyFloat);
    Check2("FSET", [](S a, S b) { return A2(0x0A, 3, a, b).F(76, 4, 6).F(87, 3, PT); }, [](u32 a, u32 b) { return Fl(a) >= Fl(b) ? 0x3F800000u : 0u; }, AnyFloat);
    // integers
    Check3("IADD3", [](S a, S b, S c) { return Iadd3(3, a, b, c); }, [](u32 a, u32 b, u32 c) { return a + b + c; });
    Check3("IADD3 -a", [](S a, S b, S c) { return Iadd3(3, -a, b, c); }, [](u32 a, u32 b, u32 c) { return b + c - a; });
    Check3("IMAD", [](S a, S b, S c) { return Imad(3, a, b, c); }, [](u32 a, u32 b, u32 c) { return a * b + c; });
    for (u32 lut : {0xC0u, 0xFCu, 0x3Cu, 0x96u, 0xE8u, 0xCAu, 0x1Bu, 0xF8u, 0x33u, 0x01u})
        Check3("LOP3", [lut](S a, S b, S c) { return Lop3(3, a, b, c, lut); }, [lut](u32 a, u32 b, u32 c) {
            u32 v = 0;
            for (u32 k = 0; k < 32; ++k) v |= (lut >> ((a >> k & 1) << 2 | (b >> k & 1) << 1 | (c >> k & 1)) & 1) << k;
            return v;
        });
    for (u32 type = 0; type < 4; ++type) for (int right = 0; right < 2; ++right) for (int hi = 0; hi < 2; ++hi) for (int wrap = 0; wrap < 2; ++wrap)
        Check3("SHF", [=](S a, S b, S c) { return Shf(3, a, b, c, type, right, hi, wrap); }, [=](u32 a, u32 b, u32 c) { return static_cast<u32>(Shift(u64{c} << 32 | a, b, type, right, wrap) >> (hi ? 32 : 0)); },
               +[]() -> u32 { return static_cast<u32>(rng() % 2 ? Any() : rng() % 70); });
    Check2("IMNMX max s32", [](S a, S b) { return A2(0x17, 3, a, b).F(73, 1, 1).F(87, 4, 15); }, [](u32 a, u32 b) { return static_cast<u32>(std::max(static_cast<i32>(a), static_cast<i32>(b))); });
    Check2("IMNMX min u32", [](S a, S b) { return A2(0x17, 3, a, b).F(87, 3, PT); }, [](u32 a, u32 b) { return std::min(a, b); });
    Check2("SGXT", [](S a, S b) { return A2(0x1A, 3, a, b).F(73, 1, 1); }, [](u32 a, u32 b) { return b >= 32 ? a : b ? static_cast<u32>(static_cast<i32>(a << (32 - b)) >> (32 - b)) : 0u; }, +[]() -> u32 { return static_cast<u32>(rng() % 2 ? Any() : rng() % 40); });
    Check2("BMSK", [](S a, S b) { return A2(0x1B, 3, a, b); }, [](u32 a, u32 b) { const u64 m = b >= 32 ? 0xFFFFFFFFull : (1ull << b) - 1; return a >= 32 ? 0u : static_cast<u32>(m << a); }, +[]() -> u32 { return static_cast<u32>(rng() % 40); });
    Check2("LEA", [](S a, S b) { return A3(0x11, 3, a, b, r(RZ)).F(75, 5, 5).F(81, 3, PT).F(87, 4, 15); }, [](u32 a, u32 b) { return (a << 5) + b; });
    Check2("FLO", [](S, S b) { return A1(0x100, 3, b).F(81, 3, PT); }, [](u32, u32 b) { return b ? 31u - static_cast<u32>(std::countl_zero(b)) : ~0u; });
    Check2("POPC", [](S, S b) { return A1(0x109, 3, b); }, [](u32, u32 b) { return static_cast<u32>(std::popcount(b)); });
    Check2("BREV", [](S, S b) { return A1(0x101, 3, b); }, [](u32, u32 b) { u32 v = 0; for (u32 k = 0; k < 32; ++k) v |= (b >> k & 1) << (31 - k); return v; });
    Check2("IABS", [](S, S b) { return A1(0x13, 3, b); }, [](u32, u32 b) { return static_cast<i32>(b) < 0 ? 0u - b : b; });
    Check2("I2F s32", [](S, S b) { return A1(0x106, 3, b).F(74, 1, 1).F(75, 2, 2).F(84, 2, 2); }, [](u32, u32 b) { return Bi(static_cast<float>(static_cast<i32>(b))); });
    Check2("I2F s16.H0", [](S, S b) { return A1(0x106, 3, b).F(74, 1, 1).F(75, 2, 2).F(84, 2, 1); }, [](u32, u32 b) { return Bi(static_cast<float>(static_cast<int16_t>(b))); });
    for (u32 ntz = 0; ntz < 2; ++ntz) Check2("F2IP u8", [ntz](S a, S b) { return A2(0x043, 3, a, b).F(64, 8, 255).F(74, 1, ntz); }, [](u32 a, u32 b) {
        const auto byte = [](u32 v) { const float f = Fl(v); return std::isnan(f) ? 0u : static_cast<u32>(std::nearbyint(std::min(std::max(f, 0.0f), 255.0f))); };
        return byte(b) | byte(a) << 8; });
    Check2("I2F u32", [](S, S b) { return A1(0x106, 3, b).F(75, 2, 2).F(84, 2, 2); }, [](u32, u32 b) { return Bi(static_cast<float>(b)); });
    Check2("F2I", [](S, S b) { return A1(0x105, 3, b).F(72, 1, 1).F(75, 2, 2).F(78, 2, 3).F(84, 2, 2); }, [](u32, u32 b) { const float x = Fl(b); return x >= 2147483648.0f ? 0x7FFFFFFFu : x < -2147483648.0f ? 0x80000000u : std::isnan(x) ? 0u : static_cast<u32>(static_cast<i32>(x)); },
           +[]() { return Bi(std::fmod(Fl(AnyFloat()), 1000000.0f)); });
    Check2("MOV", [](S, S b) { return Mov(3, b); }, [](u32, u32 b) { return b; });
    // 64-bit arithmetic through carries: a + b and a - b
    for (int n = 0; n < 500; ++n) {
        const u64 a = u64{Any()} << 32 | Any(), b = u64{Any()} << 32 | Any(), c = u64{Any()} << 32 | Any();
        const bool sub = n & 1;
        Asm p;
        // IADD3 R4, P0, P1, R0, b, R8; IADD3.X R5, R1, bh, R9, P0, P1
        p << A3(0x10, 4, r(0), sub ? -r(2) : r(2), r(8)).F(81, 3, 0).F(84, 3, 1).F(87, 4, 15).F(77, 4, 15);
        p << A3(0x10, 5, r(1), sub ? -r(3) : r(3), r(9)).F(74, 1, 1).F(87, 3, 0).F(77, 3, 1).F(81, 3, PT).F(84, 3, PT);
        // IMAD.WIDE.U32 R10 = R0 * R2 + R8:R9; LEA R12, P2 = R0 << 3 + R2; LEA.HI.X R13
        p << A3(0x25, 10, r(0), r(2), r(8)).F(81, 3, PT);
        p << A3(0x25, 14, r(0), r(2), r(8)).F(73, 1, 1).F(81, 3, PT);
        p << A3(0x11, 12, r(0), r(2), r(RZ)).F(75, 5, 3).F(81, 3, 2).F(87, 4, 15);
        p << A3(0x11, 13, r(0), r(3), r(1)).F(75, 5, 3).F(80, 1, 1).F(74, 1, 1).F(81, 3, PT).F(87, 3, 2);
        // ISETP.LT.U32 P3 = low; ISETP.LT.S32.EX P4 = high
        p << Isetp(3, r(0), r(2), 1, false);
        p << A2(0x0C, 0, r(1), r(3)).F(72, 1, 1).F(73, 1, 1).F(76, 3, 1).F(81, 3, 4).F(84, 3, PT).F(87, 3, PT).F(68, 3, 3);
        const Out o = Run(p, [&](ir::ThreadState& s) { const u64 v[3] = {a, b, c}; for (u32 k : {0u, 1u}) { s.r[k] = static_cast<u32>(a >> (32 * k)); s.r[2 + k] = static_cast<u32>(b >> (32 * k)); s.r[8 + k] = static_cast<u32>(c >> (32 * k)); } (void)v; }, "64 bits");
        if (!o.ok) break;
        const auto pair = [&](u32 k) { return u64{o.s.r[k + 1]} << 32 | o.s.r[k]; };
        CHECK(pair(4) == (sub ? a - b : a + b) + c, "%016llx %c %016llx + %016llx = %016llx", (unsigned long long)a, sub ? '-' : '+', (unsigned long long)b, (unsigned long long)c, (unsigned long long)pair(4));
        CHECK(pair(10) == u64{static_cast<u32>(a)} * static_cast<u32>(b) + c, "IMAD.WIDE.U32");
        CHECK(pair(14) == static_cast<u64>(i64{static_cast<i32>(a)} * static_cast<i32>(b)) + c, "IMAD.WIDE");
        CHECK(pair(12) == (a << 3) + b, "LEA, LEA.HI.X: %016llx not %016llx", (unsigned long long)pair(12), (unsigned long long)((a << 3) + b));
        CHECK(o.s.p[4] == (static_cast<i64>(a) < static_cast<i64>(b)), "ISETP.EX");
    }
    { // predicates: PLOP3, guards, uniform ones
        for (u32 k = 0; k < 64; ++k) {
            const u32 lut = rng() & 0xFF, lut2 = rng() & 0xFF;
            Asm p;
            p << Raw(0x81C).F(68, 3, 2).F(77, 3, 1).F(87, 3, 0).F(16, 8, lut2).F(64, 3, lut & 7).F(72, 5, lut >> 3).F(81, 3, 3).F(84, 3, 4);
            p << Mov(5, imm(77)).If(3) << Mov(5, imm(99)).If(3, true);
            p << Raw(0x882).F(16, 6, 9).F(32, 32, 1234).If(1) << Raw(0xC02).F(16, 8, 6).F(32, 6, 9).F(72, 4, 0xF).F(91, 1, 1); // UMOV under UP1, MOV R6, UR9
            const Out o = Run(p, [&](ir::ThreadState& s) { for (u32 q = 0; q < 3; ++q) s.p[q] = k >> q & 1; s.p[ir::kUniformPred + 1] = k >> 3 & 1; }, "PLOP3");
            if (!o.ok) break;
            const u32 at = (k & 1) << 2 | (k >> 1 & 1) << 1 | (k >> 2 & 1);
            CHECK(o.s.p[3] == (lut >> at & 1) && o.s.p[4] == (lut2 >> at & 1), "PLOP3 %02x %02x of %u", lut, lut2, k);
            CHECK(o.s.r[5] == (lut >> at & 1 ? 77u : 99u), "a guard");
            CHECK(o.s.r[6] == (k >> 3 & 1 ? 1234u : 0u), "a uniform guard");
        }
    }
    { // halves, F2FP, PRMT, FSWZADD's formula by lane is device work
        const auto half = [](float x) { return ir::FloatToHalf(x); };
        const u32 a = half(1.5f) | half(-2.0f) << 16, b = half(0.25f) | half(8.0f) << 16;
        Asm p;
        p << A2(0x30, 3, r(1), r(2)) << A3(0x31, 4, r(1), r(2), r(1)) << A2(0x32, 5, r(1), r(2)).F(60, 2, 3);
        p << A2(0x3E, 6, f(1.0f).k == S::Imm ? r(7) : r(7), r(8)) << A3(0x16, 9, r(1), imm(0x5410), r(2)) << A3(0x16, 10, r(1), imm(0x7632), r(2));
        const Out o = Run(p, [&](ir::ThreadState& s) { s.r[1] = a; s.r[2] = b; s.r[7] = Bi(3.0f); s.r[8] = Bi(0.5f); }, "halves");
        CHECK(o.s.r[3] == (half(1.75f) | half(6.0f) << 16), "HADD2 %08x", o.s.r[3]);
        CHECK(o.s.r[4] == (half(1.5f * 0.25f + 1.5f) | half(-18.0f) << 16), "HFMA2 %08x", o.s.r[4]);
        CHECK(o.s.r[5] == (half(12.0f) | half(-16.0f) << 16), "HMUL2 .H1_H1 %08x", o.s.r[5]);
        CHECK(o.s.r[6] == (half(0.5f) | half(3.0f) << 16), "F2FP %08x", o.s.r[6]);
        CHECK(o.s.r[9] == ((a & 0xFFFF) | b << 16) && o.s.r[10] == (a >> 16 | (b & 0xFFFF0000)), "PRMT");
        Emits(o.p, "halves");
    }
    { // functions in turns
        Asm p;
        p << Mufu(3, 1, f(0.25f)) << Mufu(4, 0, f(0.5f)) << Mufu(5, 4, f(8.0f)) << Mufu(6, 8, f(9.0f)) << Mufu(7, 9, f(0.5f));
        const Out o = Run(p, nullptr, "MUFU");
        CHECK(std::fabs(Fl(o.s.r[3]) - 1.0f) < 1e-6f && std::fabs(Fl(o.s.r[4]) + 1.0f) < 1e-6f && Fl(o.s.r[5]) == 0.125f && Fl(o.s.r[6]) == 3.0f, "MUFU");
        CHECK(std::fabs(Fl(o.s.r[7]) - std::tanh(0.5f)) < 1e-6f, "MUFU.TANH %f", Fl(o.s.r[7]));
    }
    { // a loop, an if with BSSY and BSYNC, a function called twice
        Asm p;
        p << Mov(0, imm(0)) << Mov(1, imm(0));
        p.Label("loop") << Iadd3(1, r(1), r(0), r(RZ)) << Iadd3(0, r(0), imm(1), r(RZ)) << Isetp(0, r(0), imm(10), 1, false);
        p.Bra("loop", 0);
        p.Branch(0x945, "sync") << Isetp(1, r(5), imm(3), 2, false);
        p.Bra("sync", 1, true) << Mov(6, imm(0xAA));
        p.Label("sync") << Raw(0x941).F(87, 3, PT);
        p.MovLabel(20, "back1").Branch(0x944, "function").Label("back1").MovLabel(20, "back2").Branch(0x944, "function").Label("back2") << Mov(8, r(7)) << Exit();
        p.Label("function") << Iadd3(7, r(7), imm(5), r(RZ)) << Raw(0x950).F(24, 8, 20);
        for (u32 v : {3u, 4u}) {
            const Out o = Run(p, [&](ir::ThreadState& s) { s.r[5] = v; }, "control flow");
            CHECK(o.s.r[1] == 45 && o.s.r[0] == 10, "the loop: %u", o.s.r[1]);
            CHECK(o.s.r[6] == (v == 3 ? 0xAAu : 0u), "the if");
            CHECK(o.s.r[8] == 10, "the function called twice: %u", o.s.r[8]);
            Emits(o.p, "control flow");
        }
    }
    { // a jump table in constant buffer 2 at 0x40: absolute places in the program
        Asm p;
        p << A2(0x17, 1, r(0), imm(2)).F(87, 3, PT) << Shf(1, r(1), imm(2), r(RZ), 3, false, false) << Raw(0xB82).F(16, 8, 2).F(24, 8, 1).F(38, 16, 0x40).F(54, 5, 2).F(73, 3, 4);
        const size_t at = p.words.size() * 8;
        p << Raw(0x949).F(24, 8, 2).F(87, 3, PT).F(32, 50, static_cast<u64>(-static_cast<i64>(at + 16)));
        size_t places[3];
        for (u32 k = 0; k < 3; ++k) { places[k] = p.words.size() * 8; p << Mov(3, imm(100 + k)) << Exit(); }
        const auto w = p.Finish();
        const ConstantReader table = [&](u32 slot, u32 offset, nexus::u32& v) { if (slot != 2 || offset < 0x40 || offset >= 0x4C) return false; v = static_cast<u32>(places[(offset - 0x40) / 4]); return true; };
        const Cfg cfg = BuildAmpereCfg(Reader(w), static_cast<u32>(w.size() * 8), table);
        CHECK(cfg.error.empty(), "BRX: %s", cfg.error.c_str());
        const ir::Program prog = Translate(cfg, Reader(w));
        CHECK(prog.Translated(), "BRX translated");
        if (prog.Translated()) for (u32 k = 0; k < 5; ++k) {
            ir::ThreadState s;
            s.r[0] = k;
            s.cbuf = [&](u32 slot, u32 offset) { nexus::u32 v = 0; table(slot, offset, v); return v; };
            CHECK(ir::Run(prog, s) == ir::RunResult::Exit && s.r[3] == 100 + std::min(k, 2u), "BRX case %u: %u", k, s.r[3]);
        }
    }
    { // memory: [R0.64 + UR4.64 + 0x10], sizes, a descriptor's constant buffer, root tables, local memory
        std::map<u64, u32> mem;
        for (u32 k = 0; k < 64; ++k) mem[0x500001000ull + 4 * k] = 0x01020304u * (k + 1);
        Asm p;
        const auto ldg = [](u32 rd, u32 size, u32 off) { return Raw(0x981).F(16, 8, rd).F(24, 8, 0).F(32, 6, 4).F(40, 24, off).F(72, 1, 1).F(73, 3, size).F(90, 1, 1).F(91, 1, 1); };
        p << ldg(8, 6, 0x10) << ldg(12, 1, 0x7) << ldg(13, 2, 0x22) << ldg(14, 5, 0xFFFFF0);
        p << Raw(0x582).F(16, 8, 16).F(24, 6, 6).F(38, 16, 8).F(64, 8, RZ).F(73, 3, 4).F(91, 1, 1);
        p << Raw(0xB82).F(16, 8, 17).F(24, 8, RZ).F(38, 16, 12).F(54, 5, 25).F(73, 3, 4);
        p << Raw(0x986).F(24, 8, 0).F(32, 8, 8).F(40, 24, 0x80).F(64, 6, 4).F(72, 1, 1).F(73, 3, 4).F(90, 1, 1).F(91, 1, 1);
        p << Raw(0x387).F(24, 8, RZ).F(32, 8, 9).F(40, 24, 4).F(73, 3, 4) << Raw(0x983).F(16, 8, 18).F(24, 8, RZ).F(32, 6, URZ).F(40, 24, 4).F(73, 3, 4).F(91, 1, 1);
        const auto red64 = [](u32 op, u32 off) { return Raw(0x98E).F(24, 8, 0).F(32, 8, 20).F(40, 24, off).F(64, 6, 4).F(72, 1, 1).F(73, 3, 2).F(87, 3, op).F(90, 1, 1).F(91, 1, 1); };
        p << red64(0, 0x90) << red64(6, 0x98); // RED.ADD.64, RED.OR.64 with r20, r21
        mem[0x500001090ull] = 0xFFFFFFF0u; mem[0x500001094ull] = 7; mem[0x500001098ull] = 0x100; mem[0x50000109Cull] = 0x200;
        const Out o = Run(p, [&](ir::ThreadState& s) {
            s.r[20] = 0x20; s.r[21] = 0x1000;
            s.r[0] = 0xFFFFF000; s.r[1] = 4; s.r[256 + 4] = 0x2000; s.r[256 + 5] = 0; // 0x4FFFFF000 + 0x2000
            s.r[256 + 6] = static_cast<u32>(0x500001000ull >> 4); s.r[256 + 7] = static_cast<u32>(0x500001000ull >> 36) | 0x100 << 13;
            s.global_read = [&](u64 at, nexus::u32& v) { const auto it = mem.find(at); if (it == mem.end()) return false; v = it->second; return true; };
            s.global_write = [&](u64 at, u32 v) { mem[at] = v; return true; };
        }, "memory", 64);
        for (u32 k = 0; k < 4; ++k) CHECK(o.s.r[8 + k] == 0x01020304u * (k + 5), "LDG.128 word %u: %08x", k, o.s.r[8 + k]);
        CHECK(o.s.r[12] == 2, "LDG.S8 %x", o.s.r[12]);
        CHECK(o.s.r[13] == (0x01020304u * 9) >> 16, "LDG.U16 %x", o.s.r[13]);
        CHECK(o.s.r[16] == 0x01020304u * 3, "a constant buffer by its descriptor: %08x", o.s.r[16]);
        CHECK(o.s.r[17] == CbufValue(17, 256 + 12), "root table 25");
        CHECK(mem[0x500001080ull] == o.s.r[8], "STG");
        CHECK(mem[0x500001090ull] == 0x10 && mem[0x500001094ull] == 0x1008 && mem[0x500001098ull] == 0x120 && mem[0x50000109Cull] == 0x1200, "RED of 64 bits: %x %x, %x %x", mem[0x500001090ull], mem[0x500001094ull], mem[0x500001098ull], mem[0x50000109Cull]);
        CHECK(o.s.r[18] == o.s.r[9], "STL, LDL");
    }
    { // an unknown instruction and a modifier not known are refused by name
        const auto refused = [](const I& i, const char* what) {
            Asm p;
            p << i << Exit();
            const auto w = p.Finish();
            const ir::Program q = Translate(BuildAmpereCfg(Reader(w), static_cast<u32>(w.size() * 8)), Reader(w));
            CHECK(!q.Translated() && q.unsupported[0].what.find(what) != std::string::npos, "expected '%s': %s", what, q.Translated() ? "translated" : q.unsupported[0].what.c_str());
        };
        refused(Raw(0x237), "instruction 0x237");
        refused(Raw(0xB60).F(61, 3, 6), "TEX at 0x0: texture dimension 6");
    }
    { // a register shifted into itself, and one that is written between a read and its use (the first had no end, the second gave the later value)
        Asm p;
        p << Mov(r(4).v, imm(3)) << Shf(3, r(1), r(4), r(RZ), 3, false, false, true) << Shf(1, r(1), imm(2), r(RZ), 3, false, false, true) << Shf(1, r(1), r(1), r(RZ), 3, false, false, true)
          << Mov(r(4).v, imm(5)) << Shf(5, r(3), r(4), r(RZ), 3, false, false, true) << Shf(4, r(4), imm(1), r(RZ), 3, false, false, true) << Shf(6, r(3), r(4), r(RZ), 3, false, false, true);
        const Out o = Run(p, [](ir::ThreadState& s) { s.r[1] = 3; }, "a register shifted into itself");
        CHECK(o.ok && o.s.r[3] == 24 && o.s.r[5] == 24u << 5 && o.s.r[4] == 10 && o.s.r[6] == 24u << 10 && o.s.r[1] == (12u << 12), "shifts of registers into themselves: %x %x %x %x %x", o.s.r[3], o.s.r[5], o.s.r[4], o.s.r[6], o.s.r[1]);
    }
    { // a collection of shaders is looked through: what can be translated, what cannot and why
        const auto crc = [](const u8* p, size_t n) { u32 c = ~0u; while (n--) { c ^= *p++; for (int b = 0; b < 8; ++b) c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0); } return ~c; };
        std::vector<u8> file;
        const auto put = [&file](auto v) { u8 b[sizeof v]; std::memcpy(b, &v, sizeof v); file.insert(file.end(), b, b + sizeof v); };
        for (char ch : std::string("LXSHCACH")) file.push_back(static_cast<u8>(ch));
        put(u32{2}); put(u32{32}); put(u64{0}); put(crc(file.data(), 24)); put(u32{0});
        const auto record = [&](nexus::u16 kind, u64 key, const std::vector<u8>& d) {
            const size_t at = file.size();
            put(u32{0x5243584C}); put(kind); put(nexus::u16{0}); put(static_cast<u32>(d.size())); put(key);
            put(crc(&file[at], 20));
            file.insert(file.end(), d.begin(), d.end());
            put(u64{0});
            while (file.size() % 8) file.push_back(0);
        };
        const auto program = [&](Asm a) {
            a << Exit();
            const auto w = a.Finish();
            std::vector<u8> d(68 + 80 + w.size() * 8);
            const u32 one = 1, stage = 5, count = static_cast<u32>(w.size() / 2);
            std::memcpy(&d[0], &one, 4); d[4] = 1; std::memcpy(&d[8], &stage, 4); std::memcpy(&d[24], &count, 4);
            std::memcpy(&d[148], w.data(), w.size() * 8);
            return d;
        };
        Asm good, bad;
        good << Fadd(3, r(1), r(2));
        bad << Raw(0x237);
        record(1, 1, program(good)); record(2, 5, {1, 2, 3}); record(1, 2, program(bad)); record(1, 3, program(bad)); record(1, 1, program(good));
        const std::string path = "nexus_survey_test.bin";
        const auto look = [&] { std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(file.data()), static_cast<std::streamsize>(file.size())); std::atomic<bool> stop{false}; return nexus::gpu::SurveyShaders(path, {}, stop); };
        const auto s = look();
        CHECK(s.finished && s.programs == 3 && s.translated == 1 && s.reasons.size() == 1 && s.reasons.begin()->second == 2 && !s.damaged, "survey: %s", s.Text().c_str());
        file.resize(file.size() - 100); // cut off
        CHECK(look().programs == 3, "a collection that is cut off");
        file[0] = 'X';
        CHECK(!look().error.empty(), "another file");
        std::remove(path.c_str());
    }
    std::printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
