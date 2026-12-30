// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader compiler: integer, logic, conversion and set instructions. Known cases with values
// worked out by hand; NEXUS_DUMP_WORDS=1 prints the words (checked with envydis when written).
#include <array>
#include <bit>
#include <cstring>
#include <cmath>
#include <functional>
#include <map>
#include <set>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "gpu/shader/global_bases.h"
#include "gpu/shader/ir_interp.h"
#include "gpu/shader/spirv.h"
#include "gpu/shader/translate.h"
#include "gpu/storage_image.h"
#include "shader_asm.h"
#include "tic_tsc.h"

using namespace nexus::gpu::shader;
using nexus::u32;
using nexus::i32;
using nexus::u64;
using shader_asm::Asm;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

static u32 B(float f) { return std::bit_cast<u32>(f); }
static u64 Top(u32 t) { return u64{t} << 48; }
static u64 R(u32 top, u32 rd, u32 ra, u32 rb) { return Top(top) | rd | (u64{ra} << 8) | (u64{rb} << 20) | (u64{7} << 16); }
static u64 Bit(unsigned b) { return u64{1} << b; }
static u64 F(unsigned at, u32 v) { return u64{v} << at; }
static bool g_dump = std::getenv("NEXUS_DUMP_WORDS") != nullptr;

struct Out { ir::Program p; ir::ThreadState s; bool ok; };
static Out Run(u64 w, std::initializer_list<std::pair<u32, u32>> regs, std::initializer_list<std::pair<u32, bool>> preds = {}) {
    Asm a;
    a.Emit(w);
    a.Exit();
    const auto words = a.Finish();
    if (g_dump) { for (u64 x : words) std::printf("0x%016llx ", static_cast<unsigned long long>(x)); std::printf("\n"); }
    auto read = [words](u32 o, u64& v) { if (o / 8 >= words.size()) return false; v = words[o / 8]; return true; };
    Out o;
    o.p = Translate(BuildCfg(read, 8, static_cast<u32>(words.size() * 8)), read);
    for (auto [k, v] : regs) o.s.r[k] = v;
    for (auto [k, v] : preds) o.s.p[k] = v;
    o.ok = o.p.Translated() && ir::Run(o.p, o.s) == ir::RunResult::Exit;
    if (!o.p.Translated()) std::printf("  (%s)\n", o.p.unsupported[0].what.c_str());
    return o;
}
static u32 R3(u64 w, std::initializer_list<std::pair<u32, u32>> regs) { const Out o = Run(w, regs); return o.ok ? o.s.r[3] : 0xDEADDEAD; }
static bool Refused(u64 w, const char* what) {
    Asm a; a.Emit(w); a.Exit();
    const auto words = a.Finish();
    auto read = [words](u32 o, u64& v) { if (o / 8 >= words.size()) return false; v = words[o / 8]; return true; };
    const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(words.size() * 8)), read);
    const bool ok = !p.Translated() && p.unsupported[0].what.find(what) != std::string::npos;
    if (!ok) std::printf("expected refusal '%s': %s\n", what, p.Translated() ? "translated" : p.unsupported[0].what.c_str());
    return ok;
}

int main() {
    // SHL, SHR
    CHECK(R3(R(0x5c48, 3, 1, 2), {{1, 0x80000001}, {2, 1}}) == 2, "shl 1");
    CHECK(R3(R(0x5c48, 3, 1, 2), {{1, 0x80000001}, {2, 32}}) == 0, "shl 32 gives 0");
    CHECK(R3(R(0x5c48, 3, 1, 2) | Bit(39), {{1, 0x80000001}, {2, 33}}) == 2, "shl.w 33 wraps to 1");
    CHECK(R3(R(0x5c28, 3, 1, 2) | Bit(48), {{1, 0x80000000}, {2, 4}}) == 0xF8000000u, "shr signed");
    CHECK(R3(R(0x5c28, 3, 1, 2), {{1, 0x80000000}, {2, 4}}) == 0x08000000u, "shr unsigned");
    CHECK(R3(R(0x5c28, 3, 1, 2) | Bit(48), {{1, 0x80000000}, {2, 40}}) == 0xFFFFFFFFu, "shr signed 40");
    CHECK(R3(R(0x5c28, 3, 1, 2), {{1, 0x80000000}, {2, 40}}) == 0, "shr unsigned 40");
    // LOP, LOP3
    CHECK(R3(R(0x5c40, 3, 1, 2) | F(41, 1), {{1, 0xF0}, {2, 0x0F}}) == 0xFF, "lop or");
    CHECK(R3(R(0x5c40, 3, 1, 2) | F(41, 2) | Bit(39), {{1, 0xF0}, {2, 0x0F}}) == (~0xF0u ^ 0x0Fu), "lop xor ~a");
    CHECK(R3(R(0x5c40, 3, 1, 2) | F(41, 3), {{1, 0xF0}, {2, 0x0F}}) == 0x0F, "lop pass_b");
    { const Out o = Run(R(0x5c40, 3, 1, 2) | F(44, 2) | F(48, 2), {{1, 0xF0}, {2, 0x0F}}); CHECK(o.ok && o.s.r[3] == 0 && o.s.p[2], "lop.and .z -> P2"); }
    CHECK(R3(R(0x5be0, 3, 1, 2) | F(39, 4) | F(28, 0x96), {{1, 0xFF00FF00}, {2, 0x0FF00FF0}, {4, 0x00FFFF00}}) == 0xF00F0FF0u, "lop3 0x96 (a^b^c)");
    CHECK(R3(R(0x5be0, 3, 1, 2) | F(39, 4) | F(28, 0xE8), {{1, 0b1100}, {2, 0b1010}, {4, 0b0110}}) == 0b1110, "lop3 0xe8 (majority)");
    CHECK(R3(R(0x5be0, 3, 1, 2) | F(39, 4) | F(28, 0xF0), {{1, 0x1234}, {2, 0xFFFF}, {4, 0}}) == 0x1234, "lop3 0xf0 is a");
    // ISCADD, IMNMX
    CHECK(R3(R(0x5c18, 3, 1, 2) | F(39, 4), {{1, 3}, {2, 5}}) == 53, "iscadd (3 << 4) + 5");
    CHECK(R3(R(0x5c20, 3, 1, 2) | Bit(48) | F(39, 7), {{1, 0xFFFFFFFF}, {2, 1}}) == 0xFFFFFFFFu, "imnmx signed min");
    CHECK(R3(R(0x5c20, 3, 1, 2) | F(39, 7), {{1, 0xFFFFFFFF}, {2, 1}}) == 1, "imnmx unsigned min");
    CHECK(R3(R(0x5c20, 3, 1, 2) | F(39, 7) | Bit(42), {{1, 0xFFFFFFFF}, {2, 1}}) == 0xFFFFFFFFu, "imnmx unsigned max");
    // BFE, BFI
    CHECK(R3(R(0x5c00, 3, 1, 2), {{1, 0x12345678}, {2, 0x0808}}) == 0x56, "bfe u32 pos 8 len 8");
    CHECK(R3(R(0x5c00, 3, 1, 2) | Bit(48), {{1, 0xF0}, {2, 0x0404}}) == 0xFFFFFFFFu, "bfe s32 negative field");
    CHECK(R3(R(0x5c00, 3, 1, 2) | Bit(48), {{1, 0x80000000}, {2, 0x081C}}) == 0xFFFFFFF8u, "bfe s32 field past bit 31");
    CHECK(R3(R(0x5c00, 3, 1, 2), {{1, 0x80000000}, {2, 0x081C}}) == 0x8, "bfe u32 field past bit 31");
    CHECK(R3(R(0x5c00, 3, 1, 2) | Bit(48), {{1, 0xFFFFFFFF}, {2, 0x0004}}) == 0, "bfe len 0");
    CHECK(R3(R(0x5bf0, 3, 1, 2) | F(39, 4), {{1, 0xF}, {2, 0x0804}, {4, 0xFFFF0000}}) == 0xFFFF00F0u, "bfi");
    CHECK(R3(R(0x5bf0, 3, 1, 2) | F(39, 4), {{1, 0xF}, {2, 0x0824}, {4, 0xFFFF0000}}) == 0xFFFF0000u, "bfi at pos 36 leaves c");
    // POPC, FLO
    CHECK(R3(R(0x5c08, 3, 0, 2), {{2, 0xF0F0}}) == 8, "popc");
    CHECK(R3(R(0x5c08, 3, 0, 2) | Bit(40), {{2, 0xF0F0}}) == 24, "popc ~b");
    CHECK(R3(R(0x5c30, 3, 0, 2), {{2, 0x00010000}}) == 16, "flo");
    CHECK(R3(R(0x5c30, 3, 0, 2) | Bit(41), {{2, 0x00010000}}) == 15, "flo.sh");
    CHECK(R3(R(0x5c30, 3, 0, 2), {{2, 0}}) == 0xFFFFFFFFu, "flo none");
    CHECK(R3(R(0x5c30, 3, 0, 2) | Bit(48), {{2, 0xFFFF0000}}) == 15, "flo signed");
    CHECK(R3(R(0x5c30, 3, 0, 2) | Bit(48), {{2, 0xFFFFFFFF}}) == 0xFFFFFFFFu, "flo signed -1");
    // I2F: dst f32 (bits 8..9 = 2), src size bits 10..11, signed bit 13, byte select 41..42
    CHECK(R3(R(0x5cb8, 3, 0, 2) | F(8, 2) | F(10, 2) | Bit(13), {{2, static_cast<u32>(-3)}}) == B(-3.0f), "i2f s32");
    CHECK(R3(R(0x5cb8, 3, 0, 2) | F(8, 2) | F(10, 2), {{2, 0xFFFFFFFF}}) == B(4294967296.0f), "i2f u32 rounds to 2^32");
    CHECK(R3(R(0x5cb8, 3, 0, 2) | F(8, 2) | F(10, 0) | Bit(13) | F(41, 1), {{2, 0x0000FE00}}) == B(-2.0f), "i2f s8 byte 1");
    CHECK(R3(R(0x5cb8, 3, 0, 2) | F(8, 2) | F(10, 1) | F(41, 2), {{2, 0xABCD0000}}) == B(43981.0f), "i2f u16 high half");
    CHECK(R3(R(0x5cb8, 3, 0, 2) | F(8, 2) | F(10, 2) | Bit(13) | Bit(49), {{2, static_cast<u32>(-7)}}) == B(7.0f), "i2f |s32|");
    // F2I: src f32 (bits 10..11 = 2), dst size bits 8..9, signed bit 12, rounding 39..40
    auto f2i = [](u32 size, bool sign, u32 round) { return R(0x5cb0, 3, 0, 2) | F(10, 2) | F(8, size) | (sign ? Bit(12) : 0) | F(39, round); };
    CHECK(R3(f2i(2, true, 0), {{2, B(2.5f)}}) == 2, "f2i round to even");
    CHECK(R3(f2i(2, true, 1), {{2, B(-2.5f)}}) == static_cast<u32>(-3), "f2i floor");
    CHECK(R3(f2i(2, true, 3), {{2, B(-2.5f)}}) == static_cast<u32>(-2), "f2i trunc");
    CHECK(R3(f2i(2, true, 2), {{2, B(2.1f)}}) == 3, "f2i ceil");
    CHECK(R3(f2i(2, true, 3), {{2, 0x7FC00000}}) == 0, "f2i NaN is 0");
    CHECK(R3(f2i(2, true, 3), {{2, B(3e9f)}}) == 0x7FFFFFFFu, "f2i saturates high");
    CHECK(R3(f2i(2, true, 3), {{2, B(-3e9f)}}) == 0x80000000u, "f2i saturates low");
    CHECK(R3(f2i(2, false, 3), {{2, B(-5.0f)}}) == 0, "f2i u32 of a negative");
    CHECK(R3(f2i(2, false, 3), {{2, B(5e9f)}}) == 0xFFFFFFFFu, "f2i u32 saturates");
    CHECK(R3(f2i(0, false, 3), {{2, B(300.0f)}}) == 255, "f2i u8 clamps");
    CHECK(R3(f2i(1, true, 3), {{2, B(-40000.0f)}}) == static_cast<u32>(-32768), "f2i s16 clamps");
    // I2I: dst size 8..9 signed 12, src size 10..11 signed 13, saturate 50
    CHECK(R3(R(0x5ce0, 3, 0, 2) | F(8, 1) | Bit(12) | F(10, 2) | Bit(13) | Bit(50), {{2, 70000}}) == 32767, "i2i s32 -> s16 sat");
    CHECK(R3(R(0x5ce0, 3, 0, 2) | F(8, 2) | Bit(12) | F(10, 2) | Bit(50), {{2, 0xFFFFFFFF}}) == 0x7FFFFFFFu, "i2i u32 -> s32 sat");
    CHECK(R3(R(0x5ce0, 3, 0, 2) | F(8, 2) | Bit(12) | F(10, 0) | Bit(13) | F(41, 3), {{2, 0x80000000}}) == 0xFFFFFF80u, "i2i s8 byte 3 -> s32");
    // F2F: round with bit 42
    CHECK(R3(R(0x5ca8, 3, 0, 2) | F(8, 2) | F(10, 2) | Bit(42) | F(39, 0), {{2, B(2.5f)}}) == B(2.0f), "f2f round");
    CHECK(R3(R(0x5ca8, 3, 0, 2) | F(8, 2) | F(10, 2) | Bit(42) | F(39, 1), {{2, B(-0.5f)}}) == B(-1.0f), "f2f floor");
    CHECK(R3(R(0x5ca8, 3, 0, 2) | F(8, 2) | F(10, 2) | Bit(50), {{2, B(1.7f)}}) == B(1.0f), "f2f sat");
    // FSET, ISET, PSETP
    CHECK(R3(R(0x5800, 3, 1, 2) | F(48, 1) | F(39, 7), {{1, B(1.0f)}, {2, B(2.0f)}}) == 0xFFFFFFFFu, "fset lt");
    CHECK(R3(R(0x5800, 3, 1, 2) | F(48, 1) | F(39, 7) | Bit(52), {{1, B(1.0f)}, {2, B(2.0f)}}) == B(1.0f), "fset.bf");
    CHECK(R3(R(0x5800, 3, 1, 2) | F(48, 4) | F(39, 7), {{1, B(1.0f)}, {2, B(2.0f)}}) == 0, "fset false");
    CHECK(R3(R(0x5b50, 3, 1, 2) | F(49, 1) | Bit(48) | F(39, 7) | Bit(44), {{1, 0xFFFFFFFF}, {2, 1}}) == B(1.0f), "iset.bf signed lt");
    {
        const u64 w = Top(0x5090) | (u64{3} << 3) | 4 | F(12, 1) | F(29, 2) | Bit(32) | F(24, 0) | F(39, 7) | (u64{7} << 16); // P3 = P1 & !P2, P4 = !(…)
        const Out o = Run(w, {}, {{1, true}, {2, false}});
        CHECK(o.ok && o.s.p[3] && !o.s.p[4], "psetp and");
        const Out q = Run(w, {}, {{1, true}, {2, true}});
        CHECK(q.ok && !q.s.p[3] && !q.s.p[4], "psetp and (false): the second result is of !P1, not the opposite of the first");
    }
    CHECK(Run(Top(0xf0f0) | (u64{7} << 16), {}).ok, "depbar is translated");
    // RRO + MUFU: sin, cos, exp2 of RRO's input
    {
        Asm a;
        a.Emit(R(0x5c90, 2, 0, 1));                        // RRO.SINCOS r2, r1
        a.Emit(R(0x5080, 3, 2, 0) | F(20, 1));             // MUFU.SIN r3, r2
        a.Emit(R(0x5c90, 4, 0, 1) | Bit(39));              // RRO.EX2 r4, r1
        a.Emit(R(0x5080, 5, 4, 0) | F(20, 2));             // MUFU.EX2 r5, r4
        a.Emit(R(0x5c90, 6, 0, 1));
        a.Emit(R(0x5080, 7, 6, 0) | F(20, 0));             // MUFU.COS
        a.Exit();
        const auto w = a.Finish();
        if (g_dump) { for (u64 x : w) std::printf("0x%016llx ", static_cast<unsigned long long>(x)); std::printf("\n"); }
        auto read = [w](u32 o, u64& v) { if (o / 8 >= w.size()) return false; v = w[o / 8]; return true; };
        const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(w.size() * 8)), read);
        ir::ThreadState s;
        s.r[1] = B(0.5f);
        CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit, "rro + mufu translated");
        CHECK(s.r[3] == B(std::sin(0.5f)) && s.r[5] == B(std::exp2(0.5f)) && s.r[7] == B(std::cos(0.5f)), "sin, exp2, cos");
    }
    for (const bool taken : {false, true}) { // if (p1) r2 = sin(r1); r3 = r2 + r2
        Asm a;
        a.Emit((R(0x5c90, 2, 0, 1) & ~(u64{0xF} << 16)) | (u64{1} << 16));             // @P1 RRO.SINCOS r2, r1
        a.Emit((R(0x5080, 2, 2, 0) & ~(u64{0xF} << 16)) | (u64{1} << 16) | F(20, 1)); // @P1 MUFU.SIN r2, r2
        a.Emit(R(0x5c58, 3, 2, 2));
        a.Exit();
        const auto w = a.Finish();
        auto read = [w](u32 o, u64& v) { if (o / 8 >= w.size()) return false; v = w[o / 8]; return true; };
        const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(w.size() * 8)), read);
        ir::ThreadState s;
        s.r[1] = B(0.5f); s.r[2] = B(3.0f); s.p[1] = taken;
        CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit && s.r[3] == B(taken ? std::sin(0.5f) * 2 : 6.0f), "a sine under a predicate (%d)", taken);
    }
    CHECK(R3((R(0x5c98, 3, 0, 2) & ~(u64{0xF} << 39)) | F(39, 6), {{2, 0x11223344}, {3, 0xAABBCCDD}}) == 0xAA2233DDu, "mov of two bytes");
    { // R2P.CC and P2R.CC: zero and overflow, not sign, carry as it was
        Asm a; a.Emit(Top(0x38f0) | F(8, 1) | F(16, 7) | F(20, 0xB) | Bit(40)); a.Emit(Top(0x38e8) | 3 | F(8, 255) | F(16, 7) | F(20, 0xF) | Bit(40)); a.Exit();
        const auto w = a.Finish();
        auto read = [w](u32 o, u64& v) { if (o / 8 >= w.size()) return false; v = w[o / 8]; return true; };
        const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(w.size() * 8)), read);
        ir::ThreadState s; s.r[1] = 0xD;
        CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit && s.r[3] == 0x9, "r2p.cc, p2r.cc: %x", s.r[3]);
    }
    { // RRO's result read by anything but MUFU: the value as it was
        Asm a; a.Emit(R(0x5c90, 2, 0, 1)); a.Emit(R(0x5c58, 3, 2, 2)); a.Exit();
        const auto w = a.Finish();
        auto read = [w](u32 o, u64& v) { if (o / 8 >= w.size()) return false; v = w[o / 8]; return true; };
        const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(w.size() * 8)), read);
        ir::ThreadState s; s.r[1] = B(0.5f);
        CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit && s.r[3] == B(1.0f), "rro read by fadd");
    }
    { // MUFU.SIN and EX2 without an RRO beside them take the value as it is, with its own modifiers
        CHECK(R3(R(0x5080, 3, 2, 0) | F(20, 1), {{2, B(0.5f)}}) == B(std::sin(0.5f)), "sin on its own");
        CHECK(R3(R(0x5080, 3, 2, 0) | F(20, 2) | Bit(48), {{2, B(1.5f)}}) == B(std::exp2(-1.5f)), "ex2 of a negated value");
        // FMUL's scale: D2, D4, D8, M8, M4, M2
        const float scales[7] = {1, 0.5f, 0.25f, 0.125f, 8, 4, 2};
        for (u32 k = 0; k < 7; ++k) CHECK(R3(R(0x5c68, 3, 1, 2) | F(41, k), {{1, B(3.0f)}, {2, B(5.0f)}}) == B(15.0f * scales[k]), "fmul scale %u", k);
    }
    // XMAD: register form. a.lo * b.lo + c
    CHECK(R3(R(0x5b00, 3, 1, 2) | F(39, 4), {{1, 0x12340003}, {2, 0x56780005}, {4, 100}}) == 115, "xmad lo*lo + c");
    CHECK(R3(R(0x5b00, 3, 1, 2) | F(39, 4) | Bit(53) | Bit(35), {{1, 0x00030000}, {2, 0x00050000}, {4, 0}}) == 15, "xmad hi*hi");
    CHECK(R3(R(0x5b00, 3, 1, 2) | F(39, 4) | Bit(48) | Bit(49), {{1, 0xFFFF}, {2, 0x0002}, {4, 0}}) == static_cast<u32>(-2), "xmad signed -1 * 2");
    CHECK(R3(R(0x5b00, 3, 1, 2) | F(39, 4), {{1, 0xFFFF}, {2, 0x0002}, {4, 0}}) == 0x1FFFE, "xmad unsigned 65535 * 2");
    CHECK(R3(R(0x5b00, 3, 1, 2) | F(39, 4) | Bit(36), {{1, 3}, {2, 5}, {4, 7}}) == ((15u << 16) + 7), "xmad.psl");
    CHECK(R3(R(0x5b00, 3, 1, 2) | F(39, 4) | Bit(37), {{1, 3}, {2, 0xABCD0005}, {4, 0x10000}}) == 0x0005000F, "xmad.mrg");
    CHECK(R3(R(0x5b00, 3, 1, 2) | F(39, 4) | F(50, 1), {{1, 1}, {2, 1}, {4, 0xFFFF1234}}) == 0x1235, "xmad.clo");
    CHECK(R3(R(0x5b00, 3, 1, 2) | F(39, 4) | F(50, 2), {{1, 1}, {2, 1}, {4, 0xFFFF1234}}) == 0x10000, "xmad.chi");
    CHECK(R3(R(0x5b00, 3, 1, 2) | F(39, 4) | F(50, 4), {{1, 1}, {2, 0x00020003}, {4, 1}}) == (3u + 1u + (0x00020003u << 16)), "xmad.cbcc");
    // 16-bit immediate form, and the constant-buffer forms (c3[0x8] = 0x00070006)
    CHECK(R3(Top(0x3600) | 3 | (u64{1} << 8) | F(20, 0x1234) | F(39, 0xFF) | (u64{7} << 16), {{1, 2}}) == 0x2468, "xmad immediate");
    {
        auto run = [](u64 w, std::initializer_list<std::pair<u32, u32>> regs) {
            Asm a; a.Emit(w); a.Exit();
            const auto words = a.Finish();
            if (g_dump) { for (u64 x : words) std::printf("0x%016llx ", static_cast<unsigned long long>(x)); std::printf("\n"); }
            auto read = [words](u32 o, u64& v) { if (o / 8 >= words.size()) return false; v = words[o / 8]; return true; };
            const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(words.size() * 8)), read);
            ir::ThreadState s;
            for (auto [k, v] : regs) s.r[k] = v;
            s.cbuf = [](u32 i, u32 o) { return i == 3 && o == 8 ? 0x00070006u : 0u; };
            return p.Translated() && ir::Run(p, s) == ir::RunResult::Exit ? s.r[3] : 0xDEADDEADu;
        };
        CHECK(run(Top(0x4e00) | 3 | (u64{1} << 8) | F(34, 3) | F(20, 2) | F(39, 4) | Bit(52) | (u64{7} << 16), {{1, 10}, {4, 1}}) == 71, "xmad c3[8].h1");
        CHECK(run(Top(0x5100) | 3 | (u64{1} << 8) | F(34, 3) | F(20, 2) | F(39, 4) | (u64{7} << 16), {{1, 10}, {4, 2}}) == 0x00070006u + 20, "xmad + c3[8]");
    }
    // the three-XMAD 32-bit multiply compilers emit: r0 = a*b.lo; r1 = a.lo*b.hi merged; r = a.hi*r1.hi<<16 + r0 (cbcc)
    for (auto [x, y] : {std::pair<u32, u32>{0x12345678u, 0x9ABCDEF0u}, {0xFFFFFFFFu, 0xFFFFFFFFu}, {7u, static_cast<u32>(-3)}, {0x10000u, 0x10000u}}) {
        Asm a;
        a.Emit(R(0x5b00, 5, 1, 2) | F(39, 0xFF));                       // r5 = a.lo * b.lo
        a.Emit(R(0x5b00, 6, 1, 2) | F(39, 0xFF) | Bit(35) | Bit(37));   // r6 = (a.lo * b.hi) merged with b
        a.Emit(R(0x5b00, 3, 1, 6) | F(39, 5) | Bit(53) | Bit(35) | Bit(36) | F(50, 4)); // r3 = a.hi * r6.hi << 16 + r5 + (r6 << 16)
        a.Exit();
        const auto w = a.Finish();
        auto read = [w](u32 o, u64& v) { if (o / 8 >= w.size()) return false; v = w[o / 8]; return true; };
        const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(w.size() * 8)), read);
        ir::ThreadState s;
        s.r[1] = x; s.r[2] = y;
        CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit && s.r[3] == x * y, "xmad 32-bit multiply %08x * %08x = %08x (got %08x)", x, y, x * y, s.r[3]);
    }
    CHECK(Refused(R(0x5b00, 3, 1, 2) | F(39, 4) | F(50, 3), "CSFU"), "xmad.csfu");
    // .FMZ: a zero operand gives +0 whatever the other; otherwise an ordinary multiply
    {
        const u64 fmz = R(0x5c68, 3, 1, 2) | F(44, 2);
        const u32 inf = 0x7F800000u, nan = 0x7FC00000u;
        CHECK(R3(fmz, {{1, 0}, {2, inf}}) == 0 && R3(fmz, {{1, nan}, {2, 0x80000000u}}) == 0 && R3(fmz, {{1, B(-2.0f)}, {2, 0}}) == 0, "fmul.fmz zero operand: +0");
        CHECK(R3(fmz, {{1, B(2.0f)}, {2, B(3.0f)}}) == B(6.0f) && (R3(fmz, {{1, inf}, {2, B(2.0f)}}) == inf), "fmul.fmz otherwise IEEE");
        const u64 ffma_fmz = R(0x5980, 3, 1, 2) | F(39, 4) | F(53, 2);
        CHECK(R3(ffma_fmz, {{1, inf}, {2, 0}, {4, B(5.0f)}}) == B(5.0f) && R3(ffma_fmz, {{1, B(2.0f)}, {2, B(3.0f)}, {4, B(1.0f)}}) == B(7.0f), "ffma.fmz");
    }
    // F2F to and from half: low or (.H1) high half; nearest-even rounding, overflow to infinity
    {
        const u64 widen = R(0x5ca8, 3, 0, 2) | F(8, 2) | F(10, 1);
        CHECK(R3(widen, {{2, 0x3C004000u}}) == B(2.0f) && R3(widen | Bit(41), {{2, 0x3C004000u}}) == B(1.0f), "f2f.f32.f16 low and high");
        CHECK(R3(widen, {{2, 0x0001u}}) == B(std::ldexp(1.0f, -24)) && R3(widen, {{2, 0xFC00u}}) == 0xFF800000u, "f2f.f32.f16 denormal, -inf");
        CHECK(R3(widen | Bit(45), {{2, 0x3C00u}}) == B(-1.0f), "f2f.f32.f16 negated");
        const u64 narrow = R(0x5ca8, 3, 0, 2) | F(8, 1) | F(10, 2);
        CHECK(R3(narrow, {{2, B(1.0f)}}) == 0x3C00u && R3(narrow, {{2, B(65504.0f)}}) == 0x7BFFu && R3(narrow, {{2, B(1e6f)}}) == 0x7C00u, "f2f.f16.f32 exact, max, overflow");
        CHECK(R3(narrow, {{2, B(0.1f)}}) == 0x2E66u && R3(narrow, {{2, B(-std::ldexp(1.0f, -24))}}) == 0x8001u, "f2f.f16.f32 rounding, denormal");
        CHECK(R3(narrow, {{2, B(1.0f + std::ldexp(1.0f, -11))}}) == 0x3C00u && R3(narrow, {{2, B(1.0f + 3 * std::ldexp(1.0f, -11))}}) == 0x3C02u, "f2f.f16.f32 ties to even");
        CHECK(R3(narrow | F(39, 3), {{2, B(0.1f)}}) == 0x2E66u, "f2f to half, a directed rounding done as nearest");
    }
    // IMAD: low half, .HI unsigned and signed, immediate and constant-buffer forms
    CHECK(R3(R(0x5a00, 3, 1, 2) | F(39, 4), {{1, 7}, {2, 6}, {4, 5}}) == 47, "imad");
    CHECK(R3(R(0x5a00, 3, 1, 2) | F(39, 4), {{1, 0xFFFFFFFFu}, {2, 3}, {4, 5}}) == 2, "imad low wraps");
    CHECK(R3(R(0x5a00, 3, 1, 2) | F(39, 4) | Bit(54), {{1, 0x80000000u}, {2, 4}, {4, 1}}) == 3, "imad.hi u32");
    CHECK(R3(R(0x5a00, 3, 1, 2) | F(39, 4) | Bit(54) | Bit(48) | Bit(53), {{1, static_cast<u32>(-2)}, {2, 3}, {4, 0}}) == 0xFFFFFFFFu, "imad.hi s32");
    CHECK(R3(Top(0x3400) | 3 | (u64{1} << 8) | F(20, 10) | F(39, 4) | (u64{7} << 16), {{1, 9}, {4, 1}}) == 91, "imad immediate");
    CHECK(Refused(R(0x5a00, 3, 1, 2) | F(39, 4) | Bit(54) | Bit(48), "mixed signedness"), "imad.hi mixed");
    CHECK(Refused(R(0x5a00, 3, 1, 2) | F(39, 4) | Bit(50), "IMAD .SAT"), "imad.sat");
    // 64-bit add and subtract: IADD.CC low, IADD.X high (and IADD32I)
    {
        auto run64 = [](std::initializer_list<u64> insns, std::initializer_list<std::pair<u32, u32>> regs, ir::ThreadState& s) {
            Asm a;
            for (u64 w : insns) a.Emit(w);
            a.Exit();
            const auto words = a.Finish();
            if (g_dump) { for (u64 x : words) std::printf("0x%016llx ", static_cast<unsigned long long>(x)); std::printf("\n"); }
            auto read = [words](u32 o, u64& v) { if (o / 8 >= words.size()) return false; v = words[o / 8]; return true; };
            const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(words.size() * 8)), read);
            if (!p.Translated()) std::printf("  (%s)\n", p.unsupported[0].what.c_str());
            for (auto [k, v] : regs) s.r[k] = v;
            return p.Translated() && ir::Run(p, s) == ir::RunResult::Exit;
        };
        const u64 add_cc = R(0x5c10, 4, 0, 2) | Bit(47), add_x = R(0x5c10, 5, 1, 3) | Bit(43);
        for (auto [x, y] : {std::pair<u64, u64>{0xFFFFFFFFull, 1}, {0x123456789ABCDEF0ull, 0x0FEDCBA987654321ull}, {~0ull, ~0ull}, {5, 0}}) {
            ir::ThreadState s;
            const bool ok = run64({add_cc, add_x}, {{0, static_cast<u32>(x)}, {1, static_cast<u32>(x >> 32)}, {2, static_cast<u32>(y)}, {3, static_cast<u32>(y >> 32)}}, s);
            const u64 sum = x + y, got = s.r[4] | (u64{s.r[5]} << 32);
            CHECK(ok && got == sum, "64-bit add %llx + %llx = %llx (got %llx)", (unsigned long long)x, (unsigned long long)y, (unsigned long long)sum, (unsigned long long)got);
            ir::ThreadState t;
            const bool ok2 = run64({add_cc | Bit(48), add_x | Bit(48)}, {{0, static_cast<u32>(x)}, {1, static_cast<u32>(x >> 32)}, {2, static_cast<u32>(y)}, {3, static_cast<u32>(y >> 32)}}, t);
            const u64 diff = x - y, got2 = t.r[4] | (u64{t.r[5]} << 32);
            CHECK(ok2 && got2 == diff, "64-bit subtract %llx - %llx = %llx (got %llx)", (unsigned long long)x, (unsigned long long)y, (unsigned long long)diff, (unsigned long long)got2);
        }
        { // IADD32I.CC + IADD32I.X: 0x1_FFFFFFF0 + 0x20
            ir::ThreadState s;
            const bool ok = run64({Top(0x1c00) | 4 | (u64{0} << 8) | (u64{0x20} << 20) | Bit(52) | (u64{7} << 16),
                                   Top(0x1c00) | 5 | (u64{1} << 8) | (u64{0} << 20) | Bit(53) | (u64{7} << 16)}, {{0, 0xFFFFFFF0u}, {1, 1}}, s);
            CHECK(ok && s.r[4] == 0x10 && s.r[5] == 2, "iadd32i carry chain");
        }
        // comparisons of 64-bit numbers: IADD.CC of the low words with the second negated, then ISETP.X of the high words
        auto less = [&](u64 x, u64 y, u32 cond, bool sign) {
            ir::ThreadState t;
            const u64 low = R(0x5c10, 255, 0, 2) | Bit(47) | Bit(48);
            const u64 high = Top(0x5b60) | (u64{7} << 0) | (u64{0} << 3) | (u64{1} << 8) | (u64{3} << 20) | (u64{7} << 16) | (u64{7} << 39) | Bit(43) | F(49, cond) | (sign ? Bit(48) : 0);
            const bool ok = run64({low, high}, {{0, u32(x)}, {1, u32(x >> 32)}, {2, u32(y)}, {3, u32(y >> 32)}}, t);
            return ok && t.p[0];
        };
        const u64 vs[] = {0, 1, 0xFFFFFFFF, 0x100000000, 0x1FFFFFFFF, 0x7FFFFFFFFFFFFFFF, 0x8000000000000000, 0x8000000000000001, ~u64{0}};
        int wrong = 0;
        for (u64 x : vs)
            for (u64 y : vs) {
                const long long sx = static_cast<long long>(x), sy = static_cast<long long>(y);
                const bool want[2][7] = {{false, x < y, x == y, x <= y, x > y, x != y, x >= y}, {false, sx < sy, sx == sy, sx <= sy, sx > sy, sx != sy, sx >= sy}};
                for (u32 c = 1; c < 7; ++c) for (int g = 0; g < 2; ++g) wrong += less(x, y, c, g) != want[g][c];
            }
        CHECK(wrong == 0, "64-bit comparisons with ISETP.X: %d wrong", wrong);
    }
    // global memory: 64-bit addresses in register pairs (.E), signed offsets with carry, sizes,
    // atomics; a map stands for the mapped memory
    {
        std::map<u64, u32> mem;
        const u64 base = 0x0000000500000FF0ull;
        for (u32 k = 0; k < 16; ++k) mem[base + 4 * k] = 0x11111111u * (k + 1);
        auto run = [&](std::initializer_list<u64> insns, ir::ThreadState& s) {
            Asm a;
            for (u64 w : insns) a.Emit(w);
            a.Exit();
            const auto words = a.Finish();
            if (g_dump) { for (u64 x : words) std::printf("0x%016llx ", static_cast<unsigned long long>(x)); std::printf("\n"); }
            auto read = [words](u32 o, u64& v) { if (o / 8 >= words.size()) return false; v = words[o / 8]; return true; };
            const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(words.size() * 8)), read);
            if (!p.Translated()) { std::printf("  (%s)\n", p.unsupported[0].what.c_str()); return false; }
            s.global_read = [&](u64 a, u32& v) { auto it = mem.find(a); if (it == mem.end()) return false; v = it->second; return true; };
            s.global_write = [&](u64 a, u32 v) { mem[a] = v; return true; };
            const SpirvResult r = EmitSpirv(p, SpirvStage::TestCompute);
            CHECK(r.error.empty() && CheckSpirvStructure(r.words).empty(), "global memory module: %s", r.error.c_str());
            return ir::Run(p, s) == ir::RunResult::Exit;
        };
        auto ldg = [](u32 size, u32 rd, u32 ra, i32 off) { return Top(0xeed0) | rd | (u64{ra} << 8) | (u64{static_cast<u32>(off) & 0xFFFFFF} << 20) | Bit(45) | (u64{size} << 48) | (u64{7} << 16); };
        auto stg = [](u32 size, u32 rs, u32 ra, i32 off) { return Top(0xeed8) | rs | (u64{ra} << 8) | (u64{static_cast<u32>(off) & 0xFFFFFF} << 20) | Bit(45) | (u64{size} << 48) | (u64{7} << 16); };
        auto atom = [](u32 op, u32 size, u32 rd, u32 ra, u32 rb, i32 off) { return Top(0xed00) | rd | (u64{ra} << 8) | (u64{rb} << 20) | (u64{static_cast<u32>(off) & 0xFFFFF} << 28) | Bit(48) | (u64{size} << 49) | (u64{op} << 52) | (u64{7} << 16); };
        ir::ThreadState s;
        s.r[2] = static_cast<u32>(base); s.r[3] = static_cast<u32>(base >> 32);
        s.r[10] = 0xAAAAAAAAu; s.r[11] = 0xBBBBBBBBu; s.r[12] = 5; s.r[13] = 0x80000000u;
        const bool ok = run({ldg(4, 4, 2, 0),        // r4 = [base]
                             ldg(4, 5, 2, 0x10),     // [base + 16] (crosses 0x...1000: carry into the high word)
                             ldg(5, 6, 2, 8),        // r6, r7 = [base + 8], [base + 12]
                             ldg(3, 8, 2, 6),        // s16 at base + 6: high half of the first word
                             ldg(0, 9, 2, 5),        // u8 at base + 5
                             stg(5, 10, 2, 0x20),    // [base + 32], [base + 36] = r10, r11
                             atom(0, 0, 14, 2, 12, 0x28), // add 5 at base + 40 -> old
                             atom(1, 1, 15, 2, 13, 0x2C), // signed min with 0x80000000
                             atom(8, 0, 16, 2, 12, 0x30), // exchange
                             ldg(4, 17, 2, -0x10)},  // base - 16: unmapped
                            s);
        CHECK(ok && s.r[4] == 0x11111111u && s.r[5] == 0x55555555u && s.r[6] == 0x33333333u && s.r[7] == 0x44444444u, "ldg 32 and 64 bits, carry into the high word");
        CHECK(ok && s.r[8] == 0x2222u && s.r[9] == 0x22u, "ldg s16, u8 (second word)");
        CHECK(mem[base + 0x20] == 0xAAAAAAAAu && mem[base + 0x24] == 0xBBBBBBBBu, "stg 64 bits");
        CHECK(s.r[14] == 0xBBBBBBBBu && mem[base + 0x28] == 0xBBBBBBBBu + 5, "atom add returns the old value");
        CHECK(s.r[15] == 0xCCCCCCCCu && mem[base + 0x2C] == 0x80000000u, "atom signed min");
        CHECK(s.r[16] == 0xDDDDDDDDu && mem[base + 0x30] == 5, "atom exchange");
        CHECK(Refused(atom(0, 2, 14, 2, 12, 0), "64-bit"), "64-bit atom refused");
        CHECK(Refused(Top(0xeec8) | 4 | (u64{2} << 8) | (u64{4} << 48) | (u64{7} << 16), "this LDG form"), "ldg with predicate refused");
    }
    // local memory: 32-bit, 8/16-bit (signed and not), 64-bit; out of range reads 0, stores dropped
    {
        auto run = [](std::initializer_list<u64> insns, u32 lmem, ir::ThreadState& s) {
            Asm a;
            for (u64 w : insns) a.Emit(w);
            a.Exit();
            const auto words = a.Finish();
            if (g_dump) { for (u64 x : words) std::printf("0x%016llx ", static_cast<unsigned long long>(x)); std::printf("\n"); }
            auto read = [words](u32 o, u64& v) { if (o / 8 >= words.size()) return false; v = words[o / 8]; return true; };
            ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(words.size() * 8)), read, lmem);
            if (!p.Translated()) std::printf("  (%s)\n", p.unsupported[0].what.c_str());
            const bool ok = p.Translated() && ir::Run(p, s) == ir::RunResult::Exit;
            if (ok) {
                const SpirvResult r = EmitSpirv(p, SpirvStage::TestCompute);
                CHECK(r.error.empty() && CheckSpirvStructure(r.words).empty(), "local memory module");
            }
            return std::make_pair(ok, p);
        };
        auto stl = [](u32 size, u32 rs, u32 ra, i32 off) { return Top(0xef50) | rs | (u64{ra} << 8) | (u64{static_cast<u32>(off) & 0xFFFFFF} << 20) | (u64{size} << 48) | (u64{7} << 16); };
        auto ldl = [](u32 size, u32 rd, u32 ra, i32 off) { return Top(0xef40) | rd | (u64{ra} << 8) | (u64{static_cast<u32>(off) & 0xFFFFFF} << 20) | (u64{size} << 48) | (u64{7} << 16); };
        ir::ThreadState s;
        s.r[1] = 0x11223344; s.r[2] = 8; s.r[6] = 0xAABBCCDD; s.r[7] = 0x01020304;
        auto [ok, p] = run({stl(4, 1, 2, 4),       // [12] = r1
                            ldl(4, 3, 255, 12),     // r3 = [12]
                            ldl(1, 4, 2, 5),        // r4 = s8 [13] = 0x33
                            ldl(3, 5, 2, 6),        // r5 = s16 [14] = 0x1122
                            stl(0, 6, 255, 13),     // [13] = 0xDD
                            ldl(4, 8, 255, 12),     // r8 = 0x1122DD44
                            stl(5, 6, 2, 8),        // [16], [20] = r6, r7
                            ldl(5, 10, 255, 16),    // r10, r11
                            ldl(1, 12, 255, 16),    // r12 = s8 0xDD -> 0xFFFFFFDD
                            stl(4, 1, 255, 64),     // outside 64 bytes: dropped
                            ldl(4, 13, 255, 64)},   // reads 0
                           64, s);
        CHECK(ok && s.r[3] == 0x11223344 && s.r[4] == 0x33 && s.r[5] == 0x1122 && s.r[8] == 0x1122DD44, "ldl/stl 32, 8, 16 bits");
        CHECK(ok && s.r[10] == 0xAABBCCDD && s.r[11] == 0x01020304 && s.r[12] == 0xFFFFFFDD && s.r[13] == 0, "ldl/stl 64 bits, signed byte, out of range");
        CHECK(p.local_bytes == 64, "local size recorded");
        ir::ThreadState s2;
        s2.r[3] = 7;
        CHECK(run({ldl(4, 3, 255, 0)}, 0, s2).first && s2.r[3] == 0, "local memory without a declared size reads 0");
    }
    // S2R: thread and block indices in compute programs; others refused by name
    {
        const u64 s2r = Top(0xf0c8) | 3 | (u64{7} << 16);
        Asm a; a.Emit(s2r | (u64{0x22} << 20)); a.Emit(Top(0xf0c8) | 4 | (u64{0x25} << 20) | (u64{7} << 16)); a.Exit();
        const auto words = a.Finish();
        if (g_dump) { for (u64 x : words) std::printf("0x%016llx ", static_cast<unsigned long long>(x)); std::printf("\n"); }
        auto read = [words](u32 o, u64& v) { if (o / 8 >= words.size()) return false; v = words[o / 8]; return true; };
        const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(words.size() * 8)), read);
        ir::ThreadState s;
        s.special = [](u32 sr) { return sr == 0x22 ? 7u : sr == 0x25 ? 9u : 0u; };
        CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit && s.r[3] == 7 && s.r[4] == 9, "s2r tid.y, ctaid.x");
        const SpirvResult r = EmitSpirv(p, SpirvStage::TestCompute);
        CHECK(r.error.empty() && CheckSpirvStructure(r.words).empty(), "s2r module");
        CHECK(R3(s2r | (u64{0x50} << 20) | 3, {{3, 5}}) == 0, "s2r clock reads as 0");
        CHECK(Refused(s2r | (u64{0x12} << 20), "Y direction in a compute"), "s2r y direction in compute refused");
    }
    // half-precision pairs: lane 0 = bits 15:0, lane 1 = bits 31:16
    {
        const u32 a12 = 0x40003C00u /* (1.0, 2.0) */, b = 0x34003800u /* (0.5, 0.25) */;
        const u64 hadd2 = R(0x5d10, 3, 1, 2);
        CHECK(R3(hadd2, {{1, a12}, {2, b}}) == 0x40803E00u, "hadd2 (1.5, 2.25)");
        CHECK(R3(hadd2 | F(28, 2), {{1, a12}, {2, b}}) == 0x41003E00u, "hadd2 b.h0_h0 (1.5, 2.5)");
        CHECK(R3(hadd2 | F(28, 3), {{1, a12}, {2, b}}) == 0x40803D00u, "hadd2 b.h1_h1 (1.25, 2.25)");
        CHECK(R3(hadd2 | F(47, 2), {{1, a12}, {2, b}}) == 0x3D003E00u, "hadd2 a.h0_h0 (1.5, 1.25)");
        CHECK(R3(hadd2 | F(49, 1), {{1, a12}, {2, b}}) == B(1.5f), "hadd2 .f32 result");
        CHECK(R3(hadd2 | F(49, 2), {{1, a12}, {2, b}, {3, 0xABCD1234u}}) == 0xABCD3E00u, "hadd2 .mrg_h0");
        CHECK(R3(hadd2 | F(49, 3), {{1, a12}, {2, b}, {3, 0xABCD1234u}}) == 0x40801234u, "hadd2 .mrg_h1");
        CHECK(R3(hadd2 | Bit(31), {{1, a12}, {2, b}}) == 0x3F003800u, "hadd2 neg b (0.5, 1.75)");
        CHECK(R3(hadd2 | Bit(32), {{1, a12}, {2, b}}) == 0x3C003C00u, "hadd2 .sat");
        CHECK(R3(hadd2, {{1, 0x7B537B53u}, {2, 0x7B537B53u}}) == 0x7C007C00u, "hadd2 overflow to infinity");
        CHECK(R3(R(0x5d08, 3, 1, 2), {{1, a12}, {2, b}}) == 0x38003800u, "hmul2 (0.5, 0.5)");
        CHECK(R3(R(0x5d00, 3, 1, 2) | F(39, 4), {{1, a12}, {2, b}, {4, 0x3C003C00u}}) == 0x3E003E00u, "hfma2 (1.5, 1.5)");
        CHECK(R3(R(0x5d00, 3, 1, 2) | F(39, 4) | Bit(30), {{1, a12}, {2, b}, {4, 0x3C003C00u}}) == 0xB800B800u, "hfma2 neg c (-0.5, -0.5)");
        CHECK(R3(hadd2 | F(28, 1), {{1, a12}, {2, B(0.5f)}}) == 0x41003E00u, "hadd2 b.f32 (1.5, 2.5)");
        // immediates: (-0.5, 4.0) as nine bits and a sign each; 32I: two whole halves
        const u64 himm = u64{0x3800 >> 6} << 20 | Bit(29) | u64{0x4400 >> 6} << 30;
        CHECK(R3(Top(0x7a00) | 3 | (u64{1} << 8) | (u64{7} << 16) | himm, {{1, a12}}) == 0x46003800u, "hadd2 with an immediate (0.5, 6)");
        CHECK(R3(Top(0x7800) | 3 | (u64{1} << 8) | (u64{7} << 16) | himm, {{1, a12}}) == 0x4800B800u, "hmul2 with an immediate (-0.5, 8)");
        CHECK(R3(Top(0x7000) | 3 | (u64{1} << 8) | (u64{7} << 16) | himm | F(39, 4), {{1, a12}, {4, 0x3C003C00u}}) == 0x48803800u, "hfma2 with an immediate (0.5, 9)");
        CHECK(R3(Top(0x2c00) | 3 | (u64{1} << 8) | (u64{7} << 16) | (u64{b} << 20), {{1, a12}}) == 0x40803E00u, "hadd2.32i");
        CHECK(R3(Top(0x2a00) | 3 | (u64{1} << 8) | (u64{7} << 16) | (u64{b} << 20), {{1, a12}}) == 0x38003800u, "hmul2.32i");
        CHECK(R3(Top(0x2800) | 3 | (u64{1} << 8) | (u64{7} << 16) | (u64{b} << 20), {{1, a12}, {3, 0x3C003C00u}}) == 0x3E003E00u, "hfma2.32i");
        // hset2, hsetp2: (1, 2) > (0.5, 0.25) and (1, 2) < (4, 0.25)
        CHECK(R3(R(0x5d18, 3, 1, 2) | F(35, 4) | F(39, 7), {{1, a12}, {2, 0x40003800u}}) == 0x0000FFFFu, "hset2.gt (true, false)");
        CHECK(R3(R(0x5d18, 3, 1, 2) | F(35, 4) | F(39, 7) | Bit(49), {{1, a12}, {2, b}}) == 0x3C003C00u, "hset2.bf");
        { const Out o = Run(R(0x5d20, 0, 1, 2) | F(3, 1) | F(35, 1) | F(39, 7), {{1, a12}, {2, 0x34004400u}}); CHECK(o.ok && o.s.p[1] && !o.s.p[0], "hsetp2.lt: a predicate for each lane"); }
        { const Out o = Run(R(0x5d20, 0, 1, 2) | F(3, 1) | F(35, 1) | F(39, 7) | Bit(49), {{1, a12}, {2, 0x34004400u}}); CHECK(o.ok && !o.s.p[1] && o.s.p[0], "hsetp2.lt.h_and"); }
        CHECK(R3(R(0x5d08, 3, 1, 2) | F(39, 2), {{1, 0x7C003C00u}, {2, 0x00004000u}}) == 0x00004000u, "hmul2.fmz: infinity times zero is zero");
        // a constant is one 32-bit float for both halves
        {
            Asm a; a.Emit(Top(0x7a80) | 3 | F(8, 1) | F(34, 3) | F(20, 2) | F(16, 7)); a.Exit();
            const auto w = a.Finish();
            auto read = [w](u32 o, u64& v) { if (o / 8 >= w.size()) return false; v = w[o / 8]; return true; };
            const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(w.size() * 8)), read);
            ir::ThreadState s;
            s.r[1] = a12;
            s.cbuf = [](u32 slot, u32 off) { return slot == 3 && off == 8 ? B(1.0f) : 0u; };
            CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit && s.r[3] == 0x42004000u, "hadd2 with a constant: %08x", s.r[3]);
        }
        // LOP3 without a condition for its predicate clears it
        { const Out o = Run(R(0x5be0, 3, 1, 2) | F(28, 0xF0) | F(39, 255) | F(48, 2), {{1, 5}}, {{2, true}}); CHECK(o.ok && o.s.r[3] == 5 && !o.s.p[2], "lop3's predicate"); }
    }
    // refusals
    CHECK(R3(R(0x5c28, 3, 1, 2) | Bit(40), {{1, 0x00000013}, {2, 4}}) == 0x0C800000u, "shr.brev");
    { // doubles: registers r2:r3 op r4:r5 -> r6:r7
        const auto lo = [](double d) { return static_cast<u32>(std::bit_cast<u64>(d)); };
        const auto hi = [](double d) { return static_cast<u32>(std::bit_cast<u64>(d) >> 32); };
        const auto two = [&](u64 w, double a, double b) {
            const Out o = Run(w, {{2, lo(a)}, {3, hi(a)}, {4, lo(b)}, {5, hi(b)}, {8, lo(0.5)}, {9, hi(0.5)}});
            return o.ok ? u64{o.s.r[7]} << 32 | o.s.r[6] : 0xDEADDEADull;
        };
        const auto d = [](u64 v) { return std::bit_cast<double>(v); };
        CHECK(d(two(R(0x5c70, 6, 2, 4), 1.0, 0x1p-52)) == 1.0 + 0x1p-52 && d(two(R(0x5c70, 6, 2, 4) | Bit(45), 3.0, 0.1)) == 3.0 - 0.1, "dadd, and with a negated operand");
        CHECK(d(two(R(0x5c80, 6, 2, 4) | Bit(48), 3.0, 0.1)) == 3.0 * -0.1, "dmul");
        CHECK(d(two(R(0x5b70, 6, 2, 4) | F(39, 8), 3.0, 0.1)) == std::fma(3.0, 0.1, 0.5), "dfma");
        CHECK(d(two(R(0x5c50, 6, 2, 4) | F(39, 7), 3.0, -0.1)) == -0.1 && d(two(R(0x5c50, 6, 2, 4) | F(39, 7) | Bit(42), 3.0, -0.1)) == 3.0, "dmnmx: PT the smaller, !PT the larger");
        CHECK(d(two(R(0x3870, 6, 2, 0) | F(20, 0x3FF80), 1.0, 0)) == 2.5, "dadd with an immediate (1.5)");
        CHECK(static_cast<u32>(two(R(0x5900, 6, 2, 4) | F(39, 7) | F(48, 1), 1.0, 1.0 + 0x1p-52)) == ~0u && static_cast<u32>(two(R(0x5900, 6, 2, 4) | F(39, 7) | F(48, 1) | Bit(52), 1.0, 2.0)) == B(1.0f), "dset.lt, .bf");
        CHECK(d(two(R(0x5cb8, 6, 0, 2) | F(8, 3) | F(10, 2) | Bit(13), std::bit_cast<double>(u64{0xFFFFFFFB}), 0)) == -5.0, "i2f to f64");
        CHECK(two(R(0x5cb0, 6, 0, 2) | F(10, 3) | F(8, 3) | Bit(12) | F(39, 3), -1e15 - 0.5, 0) == static_cast<u64>(-1000000000000000ll), "f2i from f64 to s64");
        CHECK(two(R(0x5cb0, 6, 0, 2) | F(10, 3) | F(8, 3) | F(39, 3), 1e30, 0) == ~0ull && static_cast<u32>(two(R(0x5cb0, 6, 0, 2) | F(10, 3) | F(8, 2) | F(39, 3), std::nan(""), 0)) == 0x80000000u, "f2i: saturation, NaN");
        CHECK(static_cast<u32>(two(R(0x5ca8, 6, 0, 2) | F(8, 2) | F(10, 3), 0.1, 0)) == B(0.1f), "f2f from f64 to f32");
        CHECK(d(two(R(0x5ca8, 6, 0, 2) | F(8, 3) | F(10, 3) | Bit(42) | F(39, 1), -2.5, 0)) == -3.0, "f2f f64.floor");
        CHECK(static_cast<u32>(two(R(0x5cb8, 6, 0, 2) | F(8, 2) | F(10, 3) | Bit(13), std::bit_cast<double>(static_cast<u64>(-(1ll << 40))), 0)) == B(-0x1p40f), "i2f from s64");
    }
    { // the scalar video instructions: a's part at bits 36..38, b's at 28..30, signs at 48 and 49, b a register with bit 50
        const std::initializer_list<std::pair<u32, u32>> in = {{1, 0x80FF7F05u}, {2, 0x00FE8003u}, {4, 0x11223344u}};
        const auto V = [&](u64 w) { return R3(w | 3 | (u64{1} << 8) | (u64{2} << 20) | (u64{4} << 39) | (u64{7} << 16) | Bit(50), in); };
        const u64 none = F(51, 7);
        CHECK(V(Top(0x2000) | none | F(36, 0) | F(28, 0)) == 8, "vadd u8.b0 + u8.b0");
        CHECK(V(Top(0x2000) | none | F(36, 3) | Bit(48) | F(28, 4) | Bit(49)) == static_cast<u32>(-128 - 32765), "vadd s8.b3 + s16.h0");
        CHECK(V(Top(0x2000) | F(51, 4) | F(36, 6) | F(28, 5)) == 0x80FF7F05u + 0xFEu + 0x11223344u, "vadd u32 + u16.h1, acc");
        CHECK(V(Top(0x2000) | F(51, 3) | F(36, 1) | F(28, 0)) == 0x11823344u, "vadd, merged into byte 2");
        CHECK(V(Top(0x2000) | F(51, 0) | F(36, 1) | F(28, 0)) == 0x00823344u, "vadd, merged into the high half");
        CHECK(V(Top(0x2000) | none | Bit(55) | F(36, 3) | Bit(48) | F(28, 0)) == 0, "vadd.sat to unsigned");
        CHECK(V(Top(0x5400) | none | F(36, 0) | F(28, 4)) == 0x7FFE, "vabsdiff");
        CHECK(V(Top(0x3A00) | none | F(36, 2) | F(28, 1)) == 0x80, "vmnmx: min of u8 0xFF and 0x80");
        CHECK(V(Top(0x3B00) | none | F(36, 2) | F(28, 1)) == 0xFF, "vmnmx: max");
        CHECK(V(Top(0x3B00) | none | F(36, 2) | Bit(48) | F(28, 1) | Bit(49)) == 0xFFFFFFFFu, "vmnmx: max of -1 and -128");
        CHECK(V(Top(0x4000) | none | Bit(43) | F(36, 2) | F(28, 1)) == 0, "vset.lt u8");
        CHECK(V(Top(0x4000) | none | Bit(47) | F(36, 2) | F(28, 1)) == 1, "vset.gt u8");
        CHECK(V(Top(0x5F00) | F(36, 5) | F(28, 4)) == 0x80FFu * 0x8003u + 0x11223344u, "vmad u16.h1 * u16.h0 + c");
        CHECK(V(Top(0x5F00) | F(51, 1) | F(36, 4) | F(28, 4)) == static_cast<u32>((u64{0x7F05} * 0x8003 + 0x11223344u) >> 7), "vmad.shr7");
        CHECK(V(Top(0x5F00) | F(51, 2) | F(36, 4) | Bit(48) | F(28, 4) | Bit(49)) == static_cast<u32>((static_cast<long long>(0x7F05) * -32765 + 0x11223344) >> 15), "vmad.shr15, signed");
        CHECK(R3(Top(0x5F00) | 3 | (u64{1} << 8) | (u64{0xFFFE} << 20) | (u64{4} << 39) | (u64{7} << 16) | Bit(49) | F(36, 0), in) == 0x11223344u - 10, "vmad u8 * -2 + c");
        const Out p = Run(Top(0x50F0) | (u64{1} << 3) | 2 | (u64{1} << 8) | (u64{2} << 20) | (u64{7} << 39) | (u64{7} << 16) | Bit(50) | Bit(47) | F(36, 2) | F(28, 1), in);
        CHECK(p.ok && p.s.p[1] && !p.s.p[2], "vsetp.gt");
    }
    CHECK(R3(R(0x5ce0, 3, 0, 2) | F(8, 1) | F(10, 2), {{2, 0x1238765u}}) == 0x8765u, "i2i u32 -> u16");
    CHECK(R3(R(0x5ce0, 3, 0, 2) | F(8, 1) | Bit(12) | F(10, 2) | Bit(13), {{2, 0x1238765u}}) == 0xFFFF8765u, "i2i s32 -> s16");
    CHECK(R3(R(0x5ce0, 3, 0, 2) | F(8, 0) | Bit(12) | F(10, 2), {{2, 0x1238765u}}) == 0x65u, "i2i u32 -> s8");
    CHECK(Refused(R(0x5c20, 3, 1, 2) | F(43, 1), "extended IMNMX"), "imnmx.xlo");
    { // global memory base pointers: traced through registers and blocks to constant-buffer words
        auto ldc = [](u32 rd, u32 cb, u32 off) { return Top(0xef90) | rd | (u64{0xFF} << 8) | (u64{off} << 20) | (u64{cb} << 36) | (u64{4} << 48) | (u64{7} << 16); };
        auto ldg = [](u32 rd, u32 ra, i32 off) { return Top(0xeed0) | rd | (u64{ra} << 8) | (u64{static_cast<u32>(off) & 0xFFFFFF} << 20) | Bit(45) | (u64{4} << 48) | (u64{7} << 16); };
        auto stg = [](u32 rs, u32 ra, i32 off) { return Top(0xeed8) | rs | (u64{ra} << 8) | (u64{static_cast<u32>(off) & 0xFFFFFF} << 20) | Bit(45) | (u64{4} << 48) | (u64{7} << 16); };
        auto build = [](const std::function<void(Asm&)>& body) {
            Asm a;
            body(a);
            a.Exit();
            const auto words = a.Finish();
            auto read = [words](u32 o, u64& v) { if (o / 8 >= words.size()) return false; v = words[o / 8]; return true; };
            return Translate(BuildCfg(read, 8, static_cast<u32>(words.size() * 8)), read);
        };
        // c[1][0x10] (low) and c[1][0x14] (high), a branch, then a load and a store through it
        auto p = build([&](Asm& a) { a.Emit(ldc(2, 1, 0x10)); a.Emit(ldc(3, 1, 0x14)); a.Bra("L"); a.Label("L"); a.Emit(ldg(4, 2, 8)); a.Emit(stg(4, 2, 0x40)); });
        auto g = FindGlobalBases(p);
        CHECK(p.Translated() && g.unresolved.empty() && g.bases == (std::set<std::pair<u32, u32>>{{1, 0x10}}), "base pointer traced across a branch: %s", g.unresolved.c_str());
        // the same register loaded from two different bases on two paths: both
        auto q = build([&](Asm& a) {
            a.Emit(ldc(2, 1, 0x10)); a.Emit(ldc(3, 1, 0x14));
            a.Bra("J", 0, false);                        // if P0: other base
            a.Bra("K");
            a.Label("J"); a.Emit(ldc(2, 1, 0x20)); a.Emit(ldc(3, 1, 0x24));
            a.Label("K"); a.Emit(ldg(4, 2, 0));
        });
        g = FindGlobalBases(q);
        CHECK(q.Translated() && g.unresolved.empty() && g.bases == (std::set<std::pair<u32, u32>>{{1, 0x10}, {1, 0x20}}), "two bases meeting: one of the two (%s)", g.unresolved.c_str());
        // a pointer or none (0); and a store through a pointer on one way, something else on the other
        for (const bool nothing : {true, false}) {
            auto one = build([&](Asm& a) {
                a.Emit(ldc(2, 1, 0x10)); a.Emit(ldc(3, 1, 0x14));
                a.Bra("J", 0, false);
                a.Bra("K");
                a.Label("J");
                if (nothing) { a.Emit(Top(0x5c98) | 2 | (u64{0xFF} << 20) | (u64{0xF} << 39) | (u64{7} << 16)); a.Emit(Top(0x5c98) | 3 | (u64{0xFF} << 20) | (u64{0xF} << 39) | (u64{7} << 16)); }
                else a.Emit(Top(0xf0c8) | 2 | (u64{0x21} << 20) | (u64{7} << 16));
                a.Label("K"); a.Emit(stg(4, 2, 0));
            });
            g = FindGlobalBases(one);
            CHECK(one.Translated() && (nothing ? g.unresolved.empty() && !g.stores_anywhere && g.written == (std::set<std::pair<u32, u32>>{{1, 0x10}}) : g.stores_anywhere), "a pointer or %s: %s", nothing ? "none" : "something else", g.unresolved.c_str());
        }
        // a pointer that only one way of several sets, with a copy and blocks between: the others never use it
        auto some = build([&](Asm& a) {
            a.Bra("J", 0, false);
            a.Bra("K");
            a.Label("J"); a.Emit(ldc(2, 1, 0x10)); a.Emit(ldc(3, 1, 0x14));
            a.Label("K"); a.Emit(ldc(5, 1, 0x40));
            a.Bra("M", 1, false);
            a.Emit(ldg(4, 2, 0));
            a.Label("M"); a.Emit(stg(5, 2, 0));
        });
        g = FindGlobalBases(some);
        CHECK(some.Translated() && g.unresolved.empty() && !g.stores_anywhere && g.bases == (std::set<std::pair<u32, u32>>{{1, 0x10}}), "a pointer set on one way only: %s", g.unresolved.c_str());
        // an address from a special register: unresolved
        auto r = build([&](Asm& a) { a.Emit(ldc(3, 1, 0x14)); a.Emit(Top(0xf0c8) | 2 | (u64{0x21} << 20) | (u64{7} << 16)); a.Emit(ldg(4, 2, 0)); });
        g = FindGlobalBases(r);
        CHECK(r.Translated() && !g.unresolved.empty(), "an address from S2R: unresolved (%s)", r.Translated() ? g.unresolved.c_str() : r.unsupported[0].what.c_str());
        // base + (index from a constant buffer + S2R) * 16: the index's word is not taken for a pointer
        auto shl = [](u32 rd, u32 ra, u32 by) { return Top(0x3848) | rd | (u64{ra} << 8) | (u64{by} << 20) | (u64{7} << 16); };
        auto add = [](u32 rd, u32 ra, u32 rb) { return Top(0x5c10) | rd | (u64{ra} << 8) | (u64{rb} << 20) | (u64{7} << 16); };
        auto s2r = [](u32 rd, u32 what) { return Top(0xf0c8) | rd | (u64{what} << 20) | (u64{7} << 16); };
        auto t = build([&](Asm& a) {
            a.Emit(ldc(5, 1, 0x40)); a.Emit(s2r(6, 0x21)); a.Emit(add(5, 5, 6)); a.Emit(shl(5, 5, 4));
            a.Emit(ldc(2, 1, 0x10)); a.Emit(ldc(3, 1, 0x14)); a.Emit(add(2, 5, 2)); a.Emit(stg(4, 2, 12));
        });
        g = FindGlobalBases(t);
        CHECK(t.Translated() && g.unresolved.empty() && !g.stores_anywhere && g.written == (std::set<std::pair<u32, u32>>{{1, 0x10}}), "an index from a constant buffer beside the pointer: %s", g.unresolved.c_str());
        // one of an array of buffers in a constant buffer, by a computed index; and with an index that is no whole element
        const auto ldcx = [&](u32 rd, u32 slot, u32 off, u32 ra) { return (ldc(rd, slot, off) & ~(u64{0xFF} << 8)) | u64{ra} << 8; };
        auto v = build([&](Asm& a) {
            a.Emit(s2r(5, 0x21)); a.Emit(shl(5, 5, 4)); a.Emit(ldcx(2, 4, 0x20, 5)); a.Emit(ldcx(3, 4, 0x24, 5)); a.Emit(s2r(6, 0x22)); a.Emit(add(2, 6, 2)); a.Emit(stg(4, 2, 4));
        });
        g = FindGlobalBases(v);
        CHECK(v.Translated() && g.unresolved.empty() && !g.stores_anywhere && g.written == (std::set<std::pair<u32, u32>>{{4 + GlobalBases::kTable, 0}}), "an array of buffers: %s", g.unresolved.c_str());
        auto v2 = build([&](Asm& a) { a.Emit(s2r(5, 0x21)); a.Emit(shl(5, 5, 3)); a.Emit(ldcx(2, 4, 0x20, 5)); a.Emit(ldcx(3, 4, 0x24, 5)); a.Emit(stg(4, 2, 4)); });
        g = FindGlobalBases(v2);
        CHECK(v2.Translated() && g.stores_anywhere, "an index of 8 bytes: not understood");
        // under one condition the registers get the pointer and the access is done; else they hold something else
        const u64 p0 = u64{7} << 16;
        auto u = build([&](Asm& a) {
            a.Emit(s2r(2, 0x21)); a.Emit(s2r(3, 0x22));
            a.Emit(0x3660000000000000ull | (2ull << 49) | (7ull << 39) | (7ull << 16) | (0ull << 20) | (2ull << 8) | (0ull << 3) | 7ull); // ISETP.EQ.AND P0, PT, R2, 0, PT
            a.Emit(ldc(2, 1, 0x10) & ~p0); a.Emit(ldc(3, 1, 0x14) & ~p0); a.Emit(stg(4, 2, 0) & ~p0);
        });
        g = FindGlobalBases(u);
        CHECK(u.Translated() && g.unresolved.empty() && !g.stores_anywhere && g.written == (std::set<std::pair<u32, u32>>{{1, 0x10}}), "a pointer set under the access's own condition: %s %s", g.unresolved.c_str(),
              u.Translated() ? "" : u.unsupported[0].what.c_str());
        // under another condition than the access's: not traced
        auto w = build([&](Asm& a) {
            a.Emit(s2r(2, 0x21)); a.Emit(s2r(3, 0x22));
            a.Emit(0x3660000000000000ull | (2ull << 49) | (7ull << 39) | (7ull << 16) | (0ull << 20) | (2ull << 8) | (0ull << 3) | 7ull);
            a.Emit(ldc(2, 1, 0x10) & ~p0); a.Emit(ldc(3, 1, 0x14) & ~p0); a.Emit(stg(4, 2, 0));
        });
        g = FindGlobalBases(w);
        CHECK(w.Translated() && g.stores_anywhere, "a pointer set under a condition that the access has not: anywhere");
    }
    { // shared memory (compute): STS, LDS, ATOMS and BAR.SYNC in a launch with 64 bytes of it
        auto sts = [](u32 rs, u32 ra, u32 off) { return Top(0xef5c) | rs | (u64{ra} << 8) | (u64{off} << 20) | (u64{7} << 16); };
        auto lds = [](u32 sz, u32 rd, u32 ra, u32 off) { return Top(0xef48 | sz) | rd | (u64{ra} << 8) | (u64{off} << 20) | (u64{7} << 16); };
        auto atoms = [](u32 op, u32 type, u32 rd, u32 ra, u32 rb, u32 off_words) {
            return Top(0xec00 | (op << 4)) | rd | (u64{ra} << 8) | (u64{rb} << 20) | (u64{type} << 28) | (u64{off_words} << 30) | (u64{7} << 16); };
        auto build = [](std::initializer_list<u64> insns, u32 shared) {
            Asm a;
            for (u64 w : insns) a.Emit(w);
            a.Exit();
            const auto words = a.Finish();
            auto read = [words](u32 o, u64& v) { if (o / 8 >= words.size()) return false; v = words[o / 8]; return true; };
            return Translate(BuildCfg(read, 8, static_cast<u32>(words.size() * 8)), read, 0, shared);
        };
        const u64 bar = 0xf0a81b8000070000ull; // BAR.SYNC 0 (as envydis decodes it)
        const ir::Program p = build({sts(0, 0xFF, 8), lds(4, 1, 0xFF, 8), atoms(0, 0, 2, 0xFF, 0, 2), atoms(1, 1, 5, 0xFF, 4, 3), bar, lds(4, 3, 0xFF, 8),
                                     lds(5, 6, 0xFF, 8), lds(4, 8, 0xFF, 0x100)}, 64);
        ir::ThreadState s;
        s.r[0] = 0x11; s.r[4] = 0xFFFFFFF0u;
        CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit, "shared memory program: %s", p.Translated() ? "" : p.unsupported[0].what.c_str());
        CHECK(s.r[1] == 0x11 && s.r[2] == 0x11 && s.r[3] == 0x22, "STS, LDS, ATOMS.ADD (old 0x11, new 0x22)");
        CHECK(s.r[5] == 0 && s.r[7] == 0xFFFFFFF0u && s.r[6] == 0x22, "ATOMS.MIN.S32 at word 3 (old 0, new -16); LDS.64 (%x %x %x)", s.r[5], s.r[6], s.r[7]);
        CHECK(s.r[8] == 0, "LDS past the declared size reads 0");
        const SpirvResult r = EmitSpirv(p, SpirvStage::TestCompute);
        CHECK(r.error.empty() && CheckSpirvStructure(r.words).empty(), "shared memory module: %s", r.error.c_str());
        if (const char* dir = std::getenv("NEXUS_SPIRV_OUT")) {
            if (FILE* f = std::fopen((std::string(dir) + "/compute_shared.spv").c_str(), "wb")) { std::fwrite(r.words.data(), 4, r.words.size(), f); std::fclose(f); }
        }
        CHECK(build({sts(0, 0xFF, 8), bar | u64{3} << 8}, 64).Translated(), "a barrier of another number");
        CHECK(!build({sts(0, 0xFF, 8)}, 0).Translated(), "shared memory without a declared size: refused");
        CHECK(build({lds(0, 1, 0xFF, 8)}, 64).Translated(), "LDS.U8");
    }
    // ---- further integer instructions (22 Dec 2026)
    const u64 imm = u64{7} << 16;
    CHECK(R3(Top(0x3c00) | 3 | (u64{1} << 8) | F(20, 0xF0) | F(39, 255) | F(48, 0x3C) | imm, {{1, 0xFF}}) == 0x0F, "lop3 immediate 0x3c (a ^ b)");
    CHECK(R3(Top(0x3c00) | 3 | (u64{1} << 8) | F(20, 0xF0) | F(39, 2) | F(48, 0xEA) | imm, {{1, 0x3C}, {2, 0x700}}) == 0x730, "lop3 immediate 0xea ((a & b) | c)");
    CHECK(R3(R(0x5c10, 3, 1, 2) | Bit(48) | Bit(49), {{1, 5}, {2, 9}}) == 15, "iadd.po adds one");
    CHECK(R3(R(0x5c10, 3, 1, 2) | Bit(50), {{1, 0x7FFFFFF0}, {2, 0x20}}) == 0x7FFFFFFFu, "iadd.sat high");
    CHECK(R3(R(0x5c10, 3, 1, 2) | Bit(50), {{1, 0x80000010}, {2, 0xFFFFFF00}}) == 0x80000000u, "iadd.sat low");
    CHECK(R3(R(0x5cc0, 3, 1, 2) | F(39, 4), {{1, 1}, {2, 20}, {4, 300}}) == 321, "iadd3");
    CHECK(R3(R(0x5cc0, 3, 1, 2) | F(39, 4) | Bit(50) | Bit(49), {{1, 1000}, {2, 20}, {4, 300}}) == 680, "iadd3 a - b - c");
    CHECK(R3(R(0x5cc0, 3, 1, 2) | F(39, 4) | F(35, 2) | F(33, 1) | F(31, 2), {{1, 0x00050000}, {2, 0xABCD0007}, {4, 0x000B1234}}) == 5 + 7 + 11, "iadd3 halves");
    CHECK(R3(R(0x5cc0, 3, 1, 2) | F(39, 4) | F(37, 2), {{1, 1}, {2, 2}, {4, 5}}) == 0x30005, "iadd3.ls");
    CHECK(R3(R(0x5cc0, 3, 1, 2) | F(39, 4) | F(37, 1), {{1, 0xFFFF0000}, {2, 0x00030000}, {4, 5}}) == 0x10002 + 5, "iadd3.rs, with the carry");
    CHECK(R3(R(0x5cc0, 3, 1, 2) | F(39, 4) | F(37, 1), {{1, 0x00050001}, {2, 0x00030002}, {4, 5}}) == 8 + 5, "iadd3.rs");
    CHECK(R3(R(0x5c98, 3, 0, 2) | F(39, 1), {{2, 77}}) == 77, "mov with mask 1");
    CHECK(Run(Top(0xe370) | (u64{7} << 16), {}).ok && Run(Top(0xe380) | (u64{7} << 16), {}).ok, "sam, ram");
    CHECK(R3(R(0x5c38, 3, 1, 2) | Bit(39) | Bit(40) | Bit(41), {{1, static_cast<u32>(-3)}, {2, 0x40000000}}) == 0xFFFFFFFFu, "imul.hi s32");
    CHECK(R3(R(0x5c38, 3, 1, 2) | Bit(39), {{1, 0xFFFFFFFFu}, {2, 0xFFFFFFFFu}}) == 0xFFFFFFFEu, "imul.hi u32");
    CHECK(R3(R(0x5c38, 3, 1, 2) | Bit(39) | Bit(40), {{1, 0xFFFFFFFFu}, {2, 0xFFFFFFFFu}}) == 0xFFFFFFFFu, "imul.hi s32 x u32: -1 * 4294967295");
    CHECK(R3(Top(0x1f00) | 3 | (u64{1} << 8) | (u64{100000} << 20) | imm, {{1, 7}}) == 700000, "imul32i");
    CHECK(R3(Top(0x1000) | 3 | (u64{1} << 8) | (u64{1000} << 20) | imm, {{1, 7}, {3, 11}}) == 7011, "imad32i adds the destination");
    CHECK(R3(Top(0x1400) | 3 | (u64{1} << 8) | (u64{0x100} << 20) | F(53, 3) | imm, {{1, 2}}) == 0x110, "iscadd32i");
    CHECK(R3(R(0x5a80, 3, 1, 2) | F(39, 4) | F(49, 3) | Bit(54), {{1, 0x00030000}, {2, 0xFFFF0004}, {4, 5}}) == 17, "imadsp u16h1 x u16h0 + u32");
    CHECK(R3(R(0x5a80, 3, 1, 2) | F(39, 4) | F(48, 3) | Bit(53), {{1, 0x00FFFFFF}, {2, 0x00FFFFFE}, {4, 5}}) == 7, "imadsp s24 x s24 + s32: (-1)(-2) + 5");
    CHECK(R3(R(0x5bd0, 3, 1, 2) | F(39, 4) | F(48, 7), {{1, 3}, {2, 5}}) == 53, "lea");
    CHECK(R3(R(0x5bd8, 3, 1, 2) | F(39, 4) | F(28, 4) | F(48, 7), {{1, 0xF0000000}, {2, 5}, {4, 1}}) == 5 + 0x1F, "lea.hi: ((1:f0000000) << 4) >> 32, plus 5");
    { // LEA.CC then LEA.HI.X: a 64-bit address, base + (index << 4)
        const u64 base = 0x5FFFFFF00, index = 0x1FFFFFFF1;
        ir::ThreadState s;
        Asm a;
        a.Emit(R(0x5bd0, 4, 0, 2) | F(39, 4) | F(48, 7) | Bit(47));
        a.Emit(R(0x5bd8, 5, 0, 3) | F(39, 1) | F(28, 4) | F(48, 7) | Bit(38));
        a.Exit();
        const auto words = a.Finish();
        auto read = [words](u32 o, u64& v) { if (o / 8 >= words.size()) return false; v = words[o / 8]; return true; };
        const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(words.size() * 8)), read);
        s.r[0] = u32(index); s.r[1] = u32(index >> 32); s.r[2] = u32(base); s.r[3] = u32(base >> 32);
        const bool ok = p.Translated() && ir::Run(p, s) == ir::RunResult::Exit;
        CHECK(ok && ((u64{s.r[5]} << 32) | s.r[4]) == base + (index << 4), "lea.cc, lea.hi.x: %08x%08x", s.r[5], s.r[4]);
    }
    for (u32 n : {0u, 1u, 13u, 31u, 32u, 33u, 50u, 63u, 64u, 90u}) { // SHF: 64-bit shifts of (r4:r1)
        const u64 v = 0x9ABCDEF012345678;
        const std::initializer_list<std::pair<u32, u32>> regs = {{1, u32(v)}, {2, n}, {4, u32(v >> 32)}};
        const u32 m = n > 64 ? 64 : n;
        const u64 l = m == 64 ? 0 : v << m, u = m == 64 ? 0 : v >> m, i = static_cast<u64>(static_cast<long long>(v) >> (m == 64 ? 63 : m));
        CHECK(R3(R(0x5bf8, 3, 1, 2) | F(39, 4) | F(37, 2), regs) == u32(l >> 32), "shf.l.u64 by %u", n);
        CHECK(R3(R(0x5cf8, 3, 1, 2) | F(39, 4) | F(37, 2), regs) == u32(u), "shf.r.u64 by %u", n);
        CHECK(R3(R(0x5cf8, 3, 1, 2) | F(39, 4) | F(37, 3), regs) == u32(i), "shf.r.s64 by %u", n);
    }
    // PRMT, the examples' values worked out from the PTX description
    CHECK(R3(R(0x5bc0, 3, 1, 2) | F(39, 4), {{1, 0x33221100}, {2, 0x7050}, {4, 0x77665544}}) == 0x77005500, "prmt default");
    CHECK(R3(R(0x5bc0, 3, 1, 2) | F(39, 4), {{1, 0x33228100}, {2, 0x9010}, {4, 0x77665544}}) == 0xFF008100, "prmt with a sign byte");
    CHECK(R3(R(0x5bc0, 3, 1, 2) | F(39, 4) | F(48, 1), {{1, 0x33221100}, {2, 1}, {4, 0x77665544}}) == 0x44332211, "prmt.f4e 1");
    CHECK(R3(R(0x5bc0, 3, 1, 2) | F(39, 4) | F(48, 2), {{1, 0x33221100}, {2, 1}, {4, 0x77665544}}) == 0x66554433, "prmt.b4e 1");
    CHECK(R3(R(0x5bc0, 3, 1, 2) | F(39, 4) | F(48, 3), {{1, 0x33221100}, {2, 2}, {4, 0}}) == 0x22222222, "prmt.rc8 2");
    CHECK(R3(R(0x5bc0, 3, 1, 2) | F(39, 4) | F(48, 6), {{1, 0x33221100}, {2, 1}, {4, 0}}) == 0x33223322, "prmt.rc16 1");
    // ICMP, FCMP
    CHECK(R3(R(0x5b40, 3, 1, 2) | F(39, 4) | F(49, 1) | Bit(48), {{1, 10}, {2, 20}, {4, 0xFFFFFFFF}}) == 10, "icmp.lt s32");
    CHECK(R3(R(0x5b40, 3, 1, 2) | F(39, 4) | F(49, 1), {{1, 10}, {2, 20}, {4, 0xFFFFFFFF}}) == 20, "icmp.lt u32");
    CHECK(R3(R(0x5ba0, 3, 1, 2) | F(39, 4) | F(48, 6), {{1, 10}, {2, 20}, {4, B(-0.0f)}}) == 10, "fcmp.ge -0");
    // P2R, R2P
    { const Out o = Run(R(0x5ce8, 3, 1, 2) | F(41, 1), {{1, 0xAABBCCDD}, {2, 0x0F}}, {{0, true}, {2, true}, {5, true}}); CHECK(o.ok && o.s.r[3] == 0xAABBC5DD, "p2r.b1: %08x", o.s.r[3]); }
    { const Out o = Run(R(0x5cf0, 0, 1, 2) | F(41, 1), {{1, 0x2A00}, {2, 0x0F}}, {{0, true}, {5, false}}); CHECK(o.ok && !o.s.p[0] && o.s.p[1] && !o.s.p[2] && o.s.p[3] && !o.s.p[5], "r2p.b1"); }
    // PSET: (P0 AND !P1) OR PT; CSET after an addition
    CHECK(R3(Top(0x5088) | 3 | F(12, 0) | F(29, 1) | Bit(32) | F(39, 7) | imm, {}) == 0, "pset");
    // a constant-buffer slot from a register: LDC.IS c[1 + (r0 >> 16)][4 + (r0 & 0xffff)]
    {
        Asm a;
        a.Emit(Top(0xef90) | 3 | (u64{0} << 8) | (u64{4} << 20) | (u64{1} << 36) | (u64{2} << 44) | (u64{4} << 48) | imm);
        a.Exit();
        const auto words = a.Finish();
        auto read = [words](u32 o, u64& v) { if (o / 8 >= words.size()) return false; v = words[o / 8]; return true; };
        const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(words.size() * 8)), read);
        ir::ThreadState s;
        s.r[0] = 0x0003FFF4;
        s.cbuf = [](u32 i, u32 o) { return i * 0x10000 + o; };
        CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit && s.r[3] == 0x4FFF8, "ldc.is: %08x %s", s.r[3], p.Translated() ? "" : p.unsupported[0].what.c_str());
        CHECK(EmitSpirv(p, SpirvStage::TestCompute).error.empty(), "ldc.is module");
    }
    // a predicated store, a byte store, INC and compare-and-swap on global memory
    {
        std::map<u64, u32> memory{{0x1000, 5}, {0x1004, 0xAABBCCDD}, {0x1008, 3}, {0x100C, 9}};
        Asm a;
        const u64 e = Bit(45);
        a.Emit((Top(0xeed8) | 2 | F(48, 4) | e) | F(20, 0) | (u64{0} << 16));             // @P0 STG [r0] = r2
        a.Emit((Top(0xeed8) | 2 | F(48, 0) | e) | F(20, 5) | imm);                        // STG.U8 [r0 + 5] = r2
        a.Emit(Top(0xed00) | 4 | F(20, 2) | F(28, 8) | Bit(48) | F(52, 3) | imm);         // ATOM.INC r4 = [r0 + 8], r2
        a.Emit(Top(0xeef0) | 5 | F(20, 6) | F(28, 12) | Bit(48) | imm);                   // ATOM.CAS r5 = [r0 + 12], r6 -> r7
        a.Exit();
        const auto words = a.Finish();
        auto read = [words](u32 o, u64& v) { if (o / 8 >= words.size()) return false; v = words[o / 8]; return true; };
        const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(words.size() * 8)), read);
        ir::ThreadState s;
        s.r[0] = 0x1000; s.r[2] = 0x103; s.r[6] = 9; s.r[7] = 77;
        s.global_read = [&](u64 at, u32& v) { auto it = memory.find(at); if (it == memory.end()) return false; v = it->second; return true; };
        s.global_write = [&](u64 at, u32 v) { memory[at] = v; return true; };
        CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit, "global memory program: %s", p.Translated() ? "" : p.unsupported[0].what.c_str());
        CHECK(memory[0x1000] == 5, "a store whose predicate is false");
        CHECK(memory[0x1004] == 0xAABB03DD, "a byte store: %08x", memory[0x1004]);
        CHECK(memory[0x1008] == 4 && s.r[4] == 3, "atom.inc below the limit");
        CHECK(memory[0x100C] == 77 && s.r[5] == 9, "atom.cas");
        const SpirvResult m = EmitSpirv(p, SpirvStage::TestCompute);
        CHECK(m.error.empty() && CheckSpirvStructure(m.words).empty(), "its module: %s", m.error.c_str());
        if (const char* dir = std::getenv("NEXUS_SPIRV_OUT"))
            if (FILE* f = std::fopen((std::string(dir) + "/global_effects.spv").c_str(), "wb")) { std::fwrite(m.words.data(), 4, m.words.size(), f); std::fclose(f); }
    }
    { // comparisons that write a register and the flags (FSET.CC, ISET.CC), and a load of four words at any place (LDG.U.128)
        Asm a;
        a.Emit(Top(0x5800) | 4 | F(8, 1) | F(20, 2) | F(39, 7) | F(48, 1) | Bit(47) | Bit(52) | imm); // FSET.BF.LT.CC r4 = r1 < r2
        a.BraCc("no", 0x02);                                                                          // BRA CC.EQ: it was false
        a.Mov32i(5, 1);
        a.Label("no");
        a.Emit(Top(0x5b50) | 6 | F(8, 1) | F(20, 2) | F(39, 7) | F(49, 1) | Bit(47) | imm);           // ISET.LT.U32.CC r6
        a.BraCc("out", 0x02);
        a.Mov32i(7, 1);
        a.Label("out");
        a.Emit(Top(0xeed7) | 8 | F(8, 0) | Bit(45) | F(20, 4) | imm);
        a.Exit();
        const auto words = a.Finish();
        auto read = [words](u32 o, u64& v) { if (o / 8 >= words.size()) return false; v = words[o / 8]; return true; };
        const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(words.size() * 8)), read);
        for (const bool less : {false, true}) {
            ir::ThreadState s;
            s.r[0] = 0x1000; s.r[1] = 0x3F800000; s.r[2] = less ? 0x40000000 : 0x3F000000; s.r[5] = s.r[7] = 9;
            s.r[1] = less ? 0x3F800000 : 0x40400000;
            s.global_read = [](u64 at, u32& v) { v = static_cast<u32>(at) * 3; return true; };
            // (r1 is the address's high word too: any value is read)
            CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit && s.r[4] == (less ? 0x3F800000u : 0u) && s.r[5] == (less ? 1u : 9u) && s.r[6] == (less ? ~0u : 0u) && s.r[7] == (less ? 1u : 9u) &&
                      s.r[8] == 0x1004 * 3 && s.r[11] == 0x1010 * 3, "FSET.CC, ISET.CC, LDG.U.128: %x %x %x %x %x (%s)", s.r[4], s.r[5], s.r[6], s.r[7], s.r[11], p.Translated() ? "" : p.unsupported[0].what.c_str());
        }
    }
    { // a function called twice: r3 = 3 r1 + 1 applied two times; and a branch on the carry flag
        Asm a;
        a.Cal("f"); a.Cal("f");
        a.Emit(R(0x5c10, 255, 5, 6) | Bit(47));      // IADD.CC r5 + r6
        a.BraCc("carry", 0x16);                      // BRA CC.HS
        a.Mov32i(7, 1); a.Exit();
        a.Label("carry"); a.Mov32i(7, 2); a.Exit();
        a.Label("f"); a.Emit(R(0x5c18, 1, 1, 1) | F(39, 1)); a.Emit(Top(0x1c00) | 1 | (u64{1} << 8) | (u64{1} << 20) | imm); a.Ret();
        const auto words = a.Finish();
        auto read = [words](u32 o, u64& v) { if (o / 8 >= words.size()) return false; v = words[o / 8]; return true; };
        const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(words.size() * 8)), read);
        for (u32 big : {0u, 1u}) {
            ir::ThreadState s;
            s.r[1] = 5; s.r[5] = 0xFFFFFFFF; s.r[6] = big;
            CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit && s.r[1] == 49 && s.r[7] == 1 + big, "CAL, RET, BRA on the carry: r1 %u r7 %u (%s)", s.r[1], s.r[7],
                  p.Translated() ? "" : p.unsupported[0].what.c_str());
        }
        CHECK(EmitSpirv(p, SpirvStage::TestCompute).error.empty(), "its module");
    }
    { // storage images: formatted stores and loads of every format, against the bytes worked out here
      // with the block-linear layout (gpu/block_linear.h) and plain C arithmetic
        using namespace shader_asm;
        using nexus::u8;
        using nexus::gpu::BlockLinear;
        std::map<u64, u32> memory;
        auto run = [&](const std::vector<u64>& code, const std::vector<tic_tsc::Words>& tics, ir::ThreadState& s, std::string& why) {
            Asm a;
            for (u64 w : code) a.Emit(w);
            a.Exit();
            const auto words = a.Finish();
            auto read = [words](u32 o, u64& v) { if (o / 8 >= words.size()) return false; v = words[o / 8]; return true; };
            const Cfg cfg = BuildCfg(read, 8, static_cast<u32>(words.size() * 8));
            const ir::Program first = Translate(cfg, read);
            auto tic = [&](const ir::ImageUse& u) { return nexus::gpu::DecodeTic(tics.at(u.handle & 0xFF).w); }; // handle k: header k
            ImageShapes shapes;
            for (const auto& u : first.images) shapes.push_back(nexus::gpu::ImageShape(tic(u)));
            const ir::Program p = Translate(cfg, read, 0, 0, shapes);
            if (!p.Translated()) { why = p.unsupported[0].what; return false; }
            std::vector<std::array<u32, ir::kImageWords>> records(p.images.size());
            for (size_t k = 0; k < records.size(); ++k)
                if (why = nexus::gpu::ImageRecord(p.images[k], tic(p.images[k]), records[k].data()); !why.empty()) return false;
            s.image = [&](u32 use, u32 word) { return records.at(use).at(word); };
            s.global_read = [&](u64 at, u32& v) { v = memory[at]; return true; };
            s.global_write = [&](u64 at, u32 v) { memory[at] = v; return true; };
            if (ir::Run(p, s) != ir::RunResult::Exit) { why = "did not run"; return false; }
            const SpirvResult m = EmitSpirv(p, SpirvStage::TestCompute);
            why = m.error.empty() ? CheckSpirvStructure(m.words) : m.error;
            if (const char* dir = std::getenv("NEXUS_SPIRV_OUT"); dir && why.empty())
                if (FILE* f = std::fopen((std::string(dir) + "/image_" + std::to_string(checks) + ".spv").c_str(), "wb")) { std::fwrite(m.words.data(), 4, m.words.size(), f); std::fclose(f); }
            return why.empty();
        };
        auto bytes = [&](u64 at, u32 n) { std::array<u8, 16> b{}; for (u32 i = 0; i < n; ++i) b[i] = static_cast<u8>(memory[(at + i) & ~3ull] >> (8 * ((at + i) & 3))); return b; };
        struct Case { u32 comp, type, size; u32 in[4]; u32 texel[4]; u32 back[4]; const char* what; };
        const u32 one = B(1.0f);
        const Case cases[] = {
            {0x01, 7, 16, {B(1.5f), B(-2.0f), 0x7F800000u, 5}, {B(1.5f), B(-2.0f), 0x7F800000u, 5}, {B(1.5f), B(-2.0f), 0x7F800000u, 5}, "RGBA32F"},
            {0x03, 7, 8, {B(1.0f), B(-2.0f), B(0.5f), B(65504.0f)}, {0xC0003C00u, 0x7BFF3800u}, {B(1.0f), B(-2.0f), B(0.5f), B(65504.0f)}, "RGBA16F"},
            {0x03, 2, 8, {one, 0, B(0.5f), B(2.0f)}, {0x0000FFFFu, 0xFFFF8000u}, {one, 0, B(32768.0f / 65535.0f), one}, "RGBA16 UNORM"},
            {0x04, 4, 8, {7, 0xFFFFFFFFu, 3, 4}, {7, 0xFFFFFFFFu}, {7, 0xFFFFFFFFu, 0, 1}, "RG32 UINT"},
            {0x08, 2, 4, {B(0.2f), one, B(-3.0f), B(0.75f)}, {0xBF00FF33u}, {B(51.0f / 255.0f), one, 0, B(191.0f / 255.0f)}, "RGBA8 UNORM"},
            {0x08, 1, 4, {one, B(-1.0f), B(0.5f), B(-9.0f)}, {0x8140817Fu}, {one, B(-1.0f), B(64.0f / 127.0f), B(-1.0f)}, "RGBA8 SNORM"},
            {0x08, 3, 4, {5, static_cast<u32>(-5), 300, static_cast<u32>(-300)}, {0x807FFB05u}, {5, static_cast<u32>(-5), 127, static_cast<u32>(-128)}, "RGBA8 SINT"},
            {0x08, 4, 4, {5, 255, 256, 0}, {0x00FFFF05u}, {5, 255, 255, 0}, "RGBA8 UINT"},
            {0x09, 2, 4, {one, 0, one, B(0.5f)}, {0xBFF003FFu}, {one, 0, one, B(2.0f / 3.0f)}, "RGB10A2 UNORM"},
            {0x0c, 7, 4, {B(0.25f), B(-1.0f), 1, 2}, {0xBC003400u}, {B(0.25f), B(-1.0f), 0, one}, "RG16F"},
            {0x0f, 4, 4, {0xDEADBEEFu, 1, 2, 3}, {0xDEADBEEFu}, {0xDEADBEEFu, 0, 0, 1}, "R32 UINT"},
            {0x15, 2, 2, {one, 0, one, 0}, {0xF81Fu}, {one, 0, one, one}, "B5G6R5"},
            {0x18, 2, 2, {one, B(0.2f), 0, 0}, {0x33FFu}, {one, B(51.0f / 255.0f), 0, one}, "RG8 UNORM"},
            {0x1b, 3, 2, {static_cast<u32>(-40000), 0, 0, 0}, {0x8000u}, {static_cast<u32>(-32768), 0, 0, 1}, "R16 SINT"},
            {0x1d, 2, 1, {B(0.4f), 0, 0, 0}, {0x66u}, {B(0.4f), 0, 0, one}, "R8 UNORM"},
            {0x21, 7, 4, {B(1.0f), B(-1.0f), B(0.5f), 0}, {0x3C0u | 0x1C0u << 22}, {one, 0, B(0.5f), one}, "R11G11B10F"},
        };
        constexpr u64 kAt = 0x1'0000'FE00ull - 0x200; // near a 4 GiB boundary's low word, so that addresses carry
        for (const Case& c : cases) {
            memory.clear();
            const u32 w = 100, h = 60, x = 77, y = 43, layer = 2;
            // a 2D array of 3 layers, block height 4 GOBs, 2 levels: the view shows level 1
            auto t = tic_tsc::BlockLinear(c.comp, c.type, kAt, 2 * w, 2 * h, 5, 2, 1, 3);
            t.Set(227, 224, 1);
            const BlockLinear l0{2 * w * c.size, 2 * h, 1, 2, 0}, l1{w * c.size, h, 1, 2, 0};
            const u64 stride = (l0.size() + l1.size() + l0.block_bytes() - 1) / l0.block_bytes() * l0.block_bytes();
            const u64 at = kAt + layer * stride + l0.size() + l1.Offset(x * c.size, y);
            for (u64 a = (at & ~3ull) - 4; a < at + 20; a += 4) memory[a] = 0xA5A5A5A5u;
            ir::ThreadState s;
            for (u32 k = 0; k < 4; ++k) s.r[8 + k] = c.in[k];
            s.r[4] = x; s.r[5] = y; s.r[6] = layer;
            s.r[20] = w; s.r[21] = y; s.r[22] = layer; // one past the row: dropped, and zeros
            std::string why;
            const bool ok = run({SustP(8, 4, 4, HandleImm(0)), SustP(8, 20, 4, HandleImm(0)), SuldP(12, 4, 4, HandleImm(0)), SuldP(16, 20, 4, HandleImm(0))}, {t}, s, why);
            CHECK(ok, "image %s: %s", c.what, why.c_str());
            if (!ok) continue;
            const auto got = bytes(at, c.size);
            CHECK(std::memcmp(got.data(), c.texel, c.size) == 0, "image %s: texel %02x%02x%02x%02x", c.what, got[3], got[2], got[1], got[0]);
            const auto before = bytes(at - 1, 1), after = bytes(at + c.size, 1);
            CHECK(before[0] == 0xA5 && after[0] == 0xA5, "image %s: neighbours", c.what);
            for (u32 k = 0; k < 4; ++k) CHECK(s.r[12 + k] == c.back[k], "image %s: load component %u %08x, expected %08x", c.what, k, s.r[12 + k], c.back[k]);
            CHECK(!(s.r[16] | s.r[17] | s.r[18] | s.r[19]), "image %s: a load outside", c.what);
        }
        { // raw accesses: 3D (block depth 4), bytes, a pitch image, a buffer; atomics through a handle read from c[1][8]
            memory.clear();
            auto vol = tic_tsc::BlockLinear(0x0f, 4, 0x40000, 40, 20, 2, 1, 0, 10);
            vol.Set(104, 102, 2);
            const BlockLinear vl{160, 20, 10, 1, 2};
            const auto pit = tic_tsc::Pitch(0x08, 4, 0x80000, 50, 10, 256);
            const auto buf = tic_tsc::Buffer(0x04, 4, 0x90004, 100);
            ir::ThreadState s;
            s.r[4] = 33; s.r[5] = 17; s.r[6] = 9; s.r[8] = 0x11223344; s.r[9] = 0x55667788;
            s.r[40] = 131; s.r[41] = 7;             // byte 131 of row 7
            s.r[42] = 99;                           // the buffer's last element
            s.r[44] = 100;                          // one past it
            s.r[60] = 5;
            s.cbuf = [](u32 slot, u32 off) { return slot == 1 && off == 8 ? 0u : 0xBADu; };
            const u64 ldc = Top(0xef94) | 50 | (u64{255} << 8) | (u64{7} << 16) | (u64{8} << 20) | (u64{1} << 36);
            std::string why;
            const u64 at = 0x40000 + vl.Offset(132, 17, 9);
            // (the handle from c[1][8] stands for header (8 / 4) = 2 in this test: see `tic`)
            const bool ok = run({SustD(8, 4, 5, HandleImm(2), 4), ldc, Suatom(30, 4, 60, 5, 50, 0), Suatom(31, 4, 60, 5, 50, 8), SustD(8, 40, 3, HandleImm(1), 0, true),
                                 SuldD(32, 40, 3, HandleImm(1), 1, true), SustD(8, 42, 1, HandleImm(0), 5), SustD(8, 44, 1, HandleImm(0), 5), SuldD(34, 42, 1, HandleImm(0), 5)},
                                {buf, pit, vol}, s, why);
            CHECK(ok, "raw image accesses: %s", why.c_str());
            CHECK(s.r[30] == 0x11223344 && s.r[31] == 0x11223349 && memory[at] == 5, "3D image: store, add, exchange (%x %x %x)", s.r[30], s.r[31], memory[at]);
            CHECK(memory[0x80000 + 7 * 256 + 128] == 0x44000000u && s.r[32] == 0x44, "pitch image: a byte (%x %x)", memory[0x80000 + 7 * 256 + 128], s.r[32]);
            CHECK(memory[0x90004 + 99 * 8] == 0x11223344 && memory[0x90008 + 99 * 8] == 0x55667788 && s.r[34] == 0x11223344 && s.r[35] == 0x55667788, "buffer image: 64 bits");
            CHECK(!memory.count(0x90004 + 100 * 8), "buffer image: past the end");
        }
        CHECK(!Refused(SustP(4, 0, 3, HandleImm(0)) & ~(u64{8} << 20), "some components"), "a partial formatted store is translated");
        CHECK(Refused(SustP(4, 0, 3, HandleImm(0)) & ~(u64{15} << 20), "no component"), "one of nothing is not");
        CHECK(Refused(SuldP(4, 0, 3, HandleReg(9)), "not made of constant buffer words"), "a handle from nowhere");
    }
    { // BRX: a switch of four cases, its table in c[1][0x40], the index clamped by IMNMX; and limited by ISETP
        for (int clamp : {1, 0}) {
            Asm a;
            if (clamp) a.Emit(Top(0x3820) | 1 | (u64{0} << 8) | (u64{3} << 20) | (u64{7} << 16) | (u64{7} << 39)); // IMNMX.U32 r1 = min(r0, 3)
            else { a.Emit(Top(0x3668) | 7 | (u64{0} << 3) | (u64{0} << 8) | (u64{3} << 20) | (u64{7} << 16) | (u64{7} << 39)); a.Bra("d", 0); a.Emit(Top(0x5c98) | 1 | (u64{0} << 20) | (u64{7} << 16) | (u64{0xF} << 39)); }
            a.Emit(Top(0x3848) | 1 | (u64{1} << 8) | (u64{2} << 20) | (u64{7} << 16));                            // SHL r1 = r1 << 2
            a.Emit(Top(0xef94) | 1 | (u64{1} << 8) | (u64{0x40} << 20) | (u64{1} << 36) | (u64{7} << 16));        // LDC r1 = c[1][r1 + 0x40]
            const u32 brx = a.Emit(0xe250000000000000ull | 0xF | (u64{1} << 8) | (u64{7} << 16));
            a.Label("a"); a.Mov32i(3, 10); a.Exit();
            a.Label("b"); a.Mov32i(3, 20); a.Exit();
            a.Label("c"); a.Mov32i(3, 30); a.Exit();
            a.Label("d"); a.Mov32i(3, 40); a.Exit();
            const auto words = a.Finish();
            const u32 table[4] = {a.labels["a"] - brx - 8, a.labels["c"] - brx - 8, a.labels["b"] - brx - 8, a.labels["d"] - brx - 8};
            auto read = [words](u32 o, u64& v) { if (o / 8 >= words.size()) return false; v = words[o / 8]; return true; };
            auto constants = [&](u32 slot, u32 off, u32& v) { if (slot != 1 || off < 0x40 || off >= 0x50) return false; v = table[(off - 0x40) / 4]; return true; };
            const Cfg cfg = BuildCfg(read, 8, static_cast<u32>(words.size() * 8), constants);
            const ir::Program p = Translate(cfg, read);
            const u32 want[6] = {10, 30, 20, 40, 40, 40};
            for (u32 k = 0; k < 6; ++k) {
                ir::ThreadState s;
                s.r[0] = k;
                s.cbuf = [&](u32 slot, u32 off) { u32 v = 0; constants(slot, off, v); return v; };
                CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit && s.r[3] == want[k], "BRX case %u: %u (%s)", k, s.r[3], p.Translated() ? "" : p.unsupported[0].what.c_str());
            }
            const SpirvResult m = EmitSpirv(p, SpirvStage::TestCompute);
            CHECK(m.error.empty() && CheckSpirvStructure(m.words).empty(), "BRX module: %s", m.error.c_str());
            CHECK(BuildCfg(read, 8, static_cast<u32>(words.size() * 8)).error.find("jump table") != std::string::npos, "BRX without its table refused");
        }
    }
    std::printf("shader ops: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
