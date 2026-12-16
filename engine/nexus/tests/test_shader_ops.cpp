// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader compiler: integer, logic, conversion and set instructions. Known cases with values
// worked out by hand; NEXUS_DUMP_WORDS=1 prints the words (checked with envydis when written).
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "gpu/shader/ir_interp.h"
#include "gpu/shader/translate.h"
#include "shader_asm.h"

using namespace nexus::gpu::shader;
using nexus::u32;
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
        CHECK(q.ok && !q.s.p[3] && q.s.p[4], "psetp and (false)");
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
    { // RRO's result read by anything but MUFU: refused
        Asm a; a.Emit(R(0x5c90, 2, 0, 1)); a.Emit(R(0x5c58, 3, 2, 2)); a.Exit();
        const auto w = a.Finish();
        auto read = [w](u32 o, u64& v) { if (o / 8 >= w.size()) return false; v = w[o / 8]; return true; };
        const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(w.size() * 8)), read);
        CHECK(!p.Translated() && p.unsupported[0].what.find("RRO result") != std::string::npos, "rro read by fadd refused");
        CHECK(Refused(R(0x5080, 3, 2, 0) | F(20, 2), "EX2 not fed by a matching RRO"), "ex2 without rro");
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
        CHECK(Refused(narrow | F(39, 3), "rounding mode other than nearest"), "f2f to half rz");
        CHECK(Refused(R(0x5ca8, 3, 0, 2) | F(8, 3) | F(10, 2), "other than 32-bit and half"), "f2f to f64");
    }
    // IMAD: low half, .HI unsigned and signed, immediate and constant-buffer forms
    CHECK(R3(R(0x5a00, 3, 1, 2) | F(39, 4), {{1, 7}, {2, 6}, {4, 5}}) == 47, "imad");
    CHECK(R3(R(0x5a00, 3, 1, 2) | F(39, 4), {{1, 0xFFFFFFFFu}, {2, 3}, {4, 5}}) == 2, "imad low wraps");
    CHECK(R3(R(0x5a00, 3, 1, 2) | F(39, 4) | Bit(54), {{1, 0x80000000u}, {2, 4}, {4, 1}}) == 3, "imad.hi u32");
    CHECK(R3(R(0x5a00, 3, 1, 2) | F(39, 4) | Bit(54) | Bit(48) | Bit(53), {{1, static_cast<u32>(-2)}, {2, 3}, {4, 0}}) == 0xFFFFFFFFu, "imad.hi s32");
    CHECK(R3(Top(0x3400) | 3 | (u64{1} << 8) | F(20, 10) | F(39, 4) | (u64{7} << 16), {{1, 9}, {4, 1}}) == 91, "imad immediate");
    CHECK(Refused(R(0x5a00, 3, 1, 2) | F(39, 4) | Bit(54) | Bit(48), "mixed signedness"), "imad.hi mixed");
    CHECK(Refused(R(0x5a00, 3, 1, 2) | F(39, 4) | Bit(50), "IMAD .SAT"), "imad.sat");
    // refusals
    CHECK(Refused(R(0x5c28, 3, 1, 2) | Bit(40), ".BREV"), "shr.brev");
    CHECK(Refused(Top(0x3c00) | 3 | (u64{7} << 16), "LOP3 with a constant-buffer or immediate"), "lop3 immediate");
    CHECK(Refused(R(0x5cb8, 3, 0, 2) | F(8, 3) | F(10, 2), "other than 32-bit"), "i2f to f64");
    CHECK(Refused(R(0x5cb0, 3, 0, 2) | F(10, 2) | F(8, 3), "64-bit"), "f2i to u64");
    CHECK(Refused(R(0x5ce0, 3, 0, 2) | F(8, 1) | F(10, 2), "without saturation"), "i2i narrowing without sat");
    CHECK(Refused(R(0x5c20, 3, 1, 2) | F(43, 1), "extended IMNMX"), "imnmx.xlo");
    std::printf("shader ops: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
