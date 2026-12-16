// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Maxwell to IR translation: known cases run through the IR interpreter, with expected
// values computed independently here. Every instruction word is printed with NEXUS_DUMP_WORDS=1
// so its encoding can be checked with envydis (done when the test was written; see SHADERS.md).
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "gpu/shader/ir_interp.h"
#include "gpu/shader/translate.h"
#include "shader_asm.h"

using namespace nexus::gpu::shader;
using nexus::u32;
using nexus::u64;
using nexus::i32;
using shader_asm::Asm;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

static u32 B(float f) { return std::bit_cast<u32>(f); }
static float Fl(u32 u) { return std::bit_cast<float>(u); }

// word builders
static u64 Top(u32 t) { return u64{t} << 48; }
static u64 R(u32 rd, u32 ra, u32 rb) { return rd | (u64{ra} << 8) | (u64{rb} << 20) | (u64{7} << 16); }
static u64 Rc(u32 rc) { return u64{rc} << 39; }
static u64 Cb(u32 index, u32 offset) { return (u64{index} << 34) | (u64{offset / 4} << 20); }
static u64 Imm20(i32 v) { return ((static_cast<u64>(v) & 0x7FFFF) << 20) | (v < 0 ? u64{1} << 56 : 0); }
static u64 FImm20(float f) { return Imm20(static_cast<i32>(static_cast<i32>(B(f)) >> 12)); }
static u64 Imm32(u32 v) { return u64{v} << 20; }
static u64 Bit(unsigned b) { return u64{1} << b; }
static u64 P39(u32 p, bool neg = false) { return (u64{p} << 39) | (neg ? Bit(42) : 0); }
static u64 Guard(u32 p, bool neg = false) { return (u64{p} << 16) | (neg ? Bit(19) : 0); } // for words built without R()

struct Run1 {
    ir::Program prog;
    ir::ThreadState st;
    ir::RunResult result;
    std::string dump;
};

static bool g_dump = std::getenv("NEXUS_DUMP_WORDS") != nullptr;

static Run1 Go(Asm& a, const ir::ThreadState& init) {
    const auto w = a.Finish();
    if (g_dump) { for (u64 x : w) std::printf("0x%016llx ", static_cast<unsigned long long>(x)); std::printf("\n"); }
    auto read = [w](u32 o, u64& v) { if (o / 8 >= w.size()) return false; v = w[o / 8]; return true; };
    const Cfg cfg = BuildCfg(read, 8, static_cast<u32>(w.size() * 8));
    Run1 r;
    r.prog = Translate(cfg, read);
    r.st = init;
    r.result = ir::Run(r.prog, r.st);
    r.dump = ir::Dump(r.prog);
    return r;
}
// one instruction then EXIT
static Run1 One(u64 word, const ir::ThreadState& init) { Asm a; a.Emit(word); a.Exit(); return Go(a, init); }
static ir::ThreadState Regs(std::initializer_list<std::pair<u32, u32>> r) {
    ir::ThreadState s;
    for (auto [k, v] : r) s.r[k] = v;
    s.cbuf = [](u32 i, u32 o) { return i == 1 && o == 0x10 ? B(3.0f) : i == 2 && o == 0x24 ? 0xCAFEF00Du : 0u; };
    return s;
}
static bool Ok(const Run1& r) { if (r.result != ir::RunResult::Exit) std::printf("%s", r.dump.c_str()); return r.result == ir::RunResult::Exit; }
static bool Refused(const Run1& r, const char* what) {
    const bool ok = !r.prog.Translated() && r.result == ir::RunResult::NotTranslated && r.prog.unsupported[0].what.find(what) != std::string::npos;
    if (!ok) std::printf("expected refusal '%s', got:\n%s", what, r.dump.c_str());
    return ok;
}

int main() {
    // ---- FADD -------------------------------------------------------------------------------------
    { auto r = One(Top(0x5c58) | R(3, 1, 2), Regs({{1, B(1.5f)}, {2, B(2.25f)}})); CHECK(Ok(r) && r.st.r[3] == B(3.75f), "fadd"); }
    { auto r = One(Top(0x5c58) | R(3, 1, 2) | Bit(48) | Bit(49), Regs({{1, B(1.5f)}, {2, B(-2.0f)}})); CHECK(Ok(r) && r.st.r[3] == B(0.5f), "fadd -a |b|"); }
    { auto r = One(Top(0x5c58) | R(3, 1, 2) | Bit(46) | Bit(45), Regs({{1, B(-1.5f)}, {2, B(2.0f)}})); CHECK(Ok(r) && r.st.r[3] == B(-0.5f), "fadd |a| -b"); }
    { auto r = One(Top(0x5c58) | R(3, 1, 2) | Bit(50), Regs({{1, B(0.75f)}, {2, B(0.5f)}})); CHECK(Ok(r) && r.st.r[3] == B(1.0f), "fadd.sat"); }
    { auto r = One(Top(0x5c58) | R(3, 1, 2) | Bit(50), Regs({{1, 0x7FC00000u}, {2, B(0.5f)}})); CHECK(Ok(r) && r.st.r[3] == 0, "fadd.sat NaN is 0"); }
    { auto r = One(Top(0x3858) | R(3, 1, 0) | FImm20(2.0f), Regs({{1, B(1.0f)}})); CHECK(Ok(r) && r.st.r[3] == B(3.0f), "fadd imm"); }
    { auto r = One(Top(0x3858) | R(3, 1, 0) | FImm20(-0.5f), Regs({{1, B(1.0f)}})); CHECK(Ok(r) && r.st.r[3] == B(0.5f), "fadd negative imm"); }
    { auto r = One(Top(0x4c58) | R(3, 1, 0) | Cb(1, 0x10), Regs({{1, B(1.0f)}})); CHECK(Ok(r) && r.st.r[3] == B(4.0f) && r.prog.cbufs_used[1], "fadd cbuf"); }
    { auto r = One(Top(0x0800) | R(3, 1, 0) | Imm32(B(0.25f)) | Bit(56), Regs({{1, B(1.0f)}})); CHECK(Ok(r) && r.st.r[3] == B(-0.75f), "fadd32i -a"); }
    { auto r = One(Top(0x5c58) | R(3, 1, 2) | Bit(44), Regs({{1, B(1.0f)}, {2, B(1.0f)}})); CHECK(Ok(r) && r.prog.notes.size() == 1, "fadd.ftz is noted"); }
    // ---- FMUL / FFMA ----------------------------------------------------------------------------
    { auto r = One(Top(0x5c68) | R(3, 1, 2) | Bit(48), Regs({{1, B(1.5f)}, {2, B(4.0f)}})); CHECK(Ok(r) && r.st.r[3] == B(-6.0f), "fmul -b"); }
    { auto r = One(Top(0x1e00) | R(3, 1, 0) | Imm32(B(0.5f)), Regs({{1, B(3.0f)}})); CHECK(Ok(r) && r.st.r[3] == B(1.5f), "fmul32i"); }
    { auto r = One(Top(0x5980) | R(4, 1, 2) | Rc(3) | Bit(49), Regs({{1, B(2.0f)}, {2, B(3.0f)}, {3, B(1.0f)}})); CHECK(Ok(r) && r.st.r[4] == B(5.0f), "ffma a*b-c"); }
    { auto r = One(Top(0x4980) | R(4, 1, 0) | Cb(1, 0x10) | Rc(3), Regs({{1, B(2.0f)}, {3, B(1.0f)}})); CHECK(Ok(r) && r.st.r[4] == B(7.0f), "ffma a*cbuf+c"); }
    { auto r = One(Top(0x5180) | R(4, 1, 0) | Cb(1, 0x10) | Rc(2), Regs({{1, B(2.0f)}, {2, B(5.0f)}})); CHECK(Ok(r) && r.st.r[4] == B(13.0f), "ffma a*b+cbuf (RC form)"); }
    { auto r = One(Top(0x3280) | R(4, 1, 0) | FImm20(0.5f) | Rc(3) | Bit(48), Regs({{1, B(4.0f)}, {3, B(1.0f)}})); CHECK(Ok(r) && r.st.r[4] == B(-1.0f), "ffma -(a*imm)+c"); }
    { auto r = One(Top(0x0c00) | R(4, 1, 0) | Imm32(B(3.0f)), Regs({{1, B(2.0f)}, {4, B(1.0f)}})); CHECK(Ok(r) && r.st.r[4] == B(7.0f), "ffma32i adds rd"); }
    { // fused: one rounding
        const float a = 1.0f + std::ldexp(1.0f, -12), c = -(1.0f + std::ldexp(1.0f, -11));
        auto r = One(Top(0x5980) | R(4, 1, 1) | Rc(3), Regs({{1, B(a)}, {3, B(c)}}));
        CHECK(Ok(r) && r.st.r[4] == B(std::fma(a, a, c)) && r.st.r[4] != B(a * a + c), "ffma is fused");
    }
    // ---- FMNMX, MUFU ----------------------------------------------------------------------------
    { auto r = One(Top(0x5c60) | R(3, 1, 2) | P39(7), Regs({{1, B(1.0f)}, {2, B(-2.0f)}})); CHECK(Ok(r) && r.st.r[3] == B(-2.0f), "fmnmx min"); }
    { auto r = One(Top(0x5c60) | R(3, 1, 2) | P39(7, true), Regs({{1, B(1.0f)}, {2, B(-2.0f)}})); CHECK(Ok(r) && r.st.r[3] == B(1.0f), "fmnmx max"); }
    { auto r = One(Top(0x5c60) | R(3, 1, 2) | P39(7), Regs({{1, 0x7FC00000u}, {2, B(2.0f)}})); CHECK(Ok(r) && r.st.r[3] == B(2.0f), "fmnmx ignores NaN"); }
    { auto r = One(Top(0x5080) | R(3, 1, 0) | (u64{4} << 20), Regs({{1, B(4.0f)}})); CHECK(Ok(r) && r.st.r[3] == B(0.25f), "mufu rcp"); }
    { auto r = One(Top(0x5080) | R(3, 1, 0) | (u64{5} << 20), Regs({{1, B(4.0f)}})); CHECK(Ok(r) && r.st.r[3] == B(0.5f), "mufu rsq"); }
    { auto r = One(Top(0x5080) | R(3, 1, 0) | (u64{3} << 20) | Bit(46), Regs({{1, B(-8.0f)}})); CHECK(Ok(r) && r.st.r[3] == B(3.0f), "mufu lg2 |a|"); }
    { auto r = One(Top(0x5080) | R(3, 1, 0) | (u64{8} << 20), Regs({{1, B(9.0f)}})); CHECK(Ok(r) && r.st.r[3] == B(3.0f), "mufu sqrt"); }
    // ---- FSETP / ISETP ----------------------------------------------------------------------------
    { // P1 = a < b, P2 = !(a < b)
        auto r = One(Top(0x5bb0) | R(0, 1, 2) | (1u << 3) | 2 | (u64{1} << 48) | P39(7), Regs({{1, B(1.0f)}, {2, B(2.0f)}}));
        CHECK(Ok(r) && r.st.p[1] && !r.st.p[2], "fsetp lt");
    }
    { // NaN: lt false, ltu true
        auto r = One(Top(0x5bb0) | R(0, 1, 2) | (1u << 3) | 7 | (u64{1} << 48) | P39(7), Regs({{1, 0x7FC00000u}, {2, B(2.0f)}}));
        CHECK(Ok(r) && !r.st.p[1], "fsetp lt with NaN");
        auto u = One(Top(0x5bb0) | R(0, 1, 2) | (1u << 3) | 7 | (u64{9} << 48) | P39(7), Regs({{1, 0x7FC00000u}, {2, B(2.0f)}}));
        CHECK(Ok(u) && u.st.p[1], "fsetp ltu with NaN");
    }
    { // OR with P3 (true): both outputs true
        ir::ThreadState s = Regs({{1, B(3.0f)}, {2, B(2.0f)}}); s.p[3] = true;
        auto r = One(Top(0x5bb0) | R(0, 1, 2) | (1u << 3) | 2 | (u64{1} << 48) | (u64{1} << 45) | P39(3), s);
        CHECK(Ok(r) && r.st.p[1] && r.st.p[2], "fsetp .or");
    }
    { // signed and unsigned compare of -1 and 1
        auto s = One(Top(0x5b60) | R(0, 1, 2) | (1u << 3) | 7 | Bit(48) | (u64{1} << 49) | P39(7), Regs({{1, 0xFFFFFFFFu}, {2, 1}}));
        auto u = One(Top(0x5b60) | R(0, 1, 2) | (1u << 3) | 7 | (u64{1} << 49) | P39(7), Regs({{1, 0xFFFFFFFFu}, {2, 1}}));
        CHECK(Ok(s) && Ok(u) && s.st.p[1] && !u.st.p[1], "isetp signed / unsigned");
    }
    { auto r = One(Top(0x3660) | R(0, 1, 0) | (1u << 3) | 7 | Bit(48) | (u64{2} << 49) | Imm20(-5) | P39(7), Regs({{1, static_cast<u32>(-5)}})); CHECK(Ok(r) && r.st.p[1], "isetp eq imm -5"); }
    // ---- integer, moves --------------------------------------------------------------------------
    { auto r = One(Top(0x5c10) | R(3, 1, 2) | Bit(48), Regs({{1, 10}, {2, 3}})); CHECK(Ok(r) && r.st.r[3] == 7, "iadd a-b"); }
    { auto r = One(Top(0x3810) | R(3, 1, 0) | Imm20(-5), Regs({{1, 10}})); CHECK(Ok(r) && r.st.r[3] == 5, "iadd imm -5"); }
    { auto r = One(Top(0x1c00) | R(3, 1, 0) | Imm32(0x10000), Regs({{1, 1}})); CHECK(Ok(r) && r.st.r[3] == 0x10001, "iadd32i"); }
    { auto r = One(Top(0x4c98) | R(3, 0, 0) | Cb(2, 0x24) | Rc(0xF), Regs({})); CHECK(Ok(r) && r.st.r[3] == 0xCAFEF00D, "mov cbuf"); }
    { auto r = One(Top(0x0100) | (u64{0xF} << 12) | (u64{7} << 16) | 5 | Imm32(0x12345678), Regs({})); CHECK(Ok(r) && r.st.r[5] == 0x12345678, "mov32i"); }
    { ir::ThreadState s = Regs({{1, 11}, {2, 22}}); s.p[2] = true;
      auto r = One(Top(0x5ca0) | R(3, 1, 2) | P39(2, true), s); CHECK(Ok(r) && r.st.r[3] == 22, "sel !P2"); }
    { auto r = One(Top(0x0400) | R(3, 1, 0) | Imm32(0x0F0F0F0F) | (u64{2} << 53) | Bit(55), Regs({{1, 0x00FF00FF}})); CHECK(Ok(r) && r.st.r[3] == (~0x00FF00FFu ^ 0x0F0F0F0Fu), "lop32i xor ~a"); }
    { auto r = One(Top(0x0400) | R(3, 1, 0) | Imm32(0x1234) | (u64{3} << 53), Regs({{1, 7}})); CHECK(Ok(r) && r.st.r[3] == 0x1234, "lop32i pass_b"); }
    { auto r = One(Top(0x5c58) | R(255, 1, 255), Regs({{1, B(1.0f)}})); CHECK(Ok(r) && r.st.r[255] == 0, "RZ write dropped"); }
    // ---- guard predicates --------------------------------------------------------------------------
    { ir::ThreadState s = Regs({{1, 99}}); s.p[0] = false;
      auto r = One(Top(0x0100) | (u64{0xF} << 12) | 1 | Imm32(5) | Guard(0), s); CHECK(Ok(r) && r.st.r[1] == 99, "@P0 false keeps"); }
    { ir::ThreadState s = Regs({{1, 99}}); s.p[0] = false;
      auto r = One(Top(0x0100) | (u64{0xF} << 12) | 1 | Imm32(5) | Guard(0, true), s); CHECK(Ok(r) && r.st.r[1] == 5, "@!P0 writes"); }
    // ---- a loop: r0 = 1 + 2 + ... + 10 --------------------------------------------------------------
    {
        Asm a;
        a.Mov32i(0, 0);
        a.Mov32i(1, 1);
        a.Pbk("out");
        a.Label("loop");
        a.Emit(Top(0x5c10) | R(0, 0, 1));                                                   // r0 += r1
        a.Emit(Top(0x1c00) | R(1, 1, 0) | Imm32(1));                                        // r1 += 1
        a.Emit(Top(0x3660) | R(0, 1, 0) | (0u << 3) | 7 | Bit(48) | (u64{4} << 49) | Imm20(10) | P39(7)); // P0 = r1 > 10
        a.Brk(0);
        a.Bra("loop");
        a.Label("out");
        a.Exit();
        auto r = Go(a, Regs({}));
        CHECK(Ok(r) && r.st.r[0] == 55 && r.st.r[1] == 11, "loop sum %u", r.st.r[0]);
    }
    // ---- a loop with continue (PCNT/CONT): r0 = 1 + 3 + 4 (2 skipped) ---------------------------------
    {
        Asm a;
        a.Mov32i(0, 0);
        a.Mov32i(1, 0);
        a.Pbk("out");
        a.Label("loop");
        a.Pcnt("loop");
        a.Emit(Top(0x1c00) | R(1, 1, 0) | Imm32(1));                                        // r1 += 1
        a.Emit(Top(0x3660) | R(0, 1, 0) | 7 | Bit(48) | (u64{4} << 49) | Imm20(4) | P39(7));  // P0 = r1 > 4
        a.Brk(0);
        a.Emit(Top(0x3660) | R(8, 1, 0) | 7 | Bit(48) | (u64{2} << 49) | Imm20(2) | P39(7));  // P1 = r1 == 2
        a.Cont(1);
        a.Emit(Top(0x5c10) | R(0, 0, 1));                                                   // r0 += r1
        a.Cont();
        a.Label("out");
        a.Exit();
        auto r = Go(a, Regs({}));
        CHECK(Ok(r) && r.st.r[0] == 8 && r.st.r[1] == 5, "loop with continue: sum %u", r.st.r[0]);
    }
    { // a branch to a scheduling word goes to the group's first instruction (regression: the UAM
      // sample control.vert was refused, 16 Dec 2026)
        Asm a;
        a.Emit(0xe24000000000000full | (u64{0x10} << 20) | (u64{7} << 16)); // BRA to 0x20 (scheduling word of the next group)
        a.Mov32i(1, 1);
        a.Exit();
        a.Mov32i(1, 2); // at 0x28
        a.Exit();
        auto r = Go(a, Regs({}));
        CHECK(Ok(r) && r.st.r[1] == 2, "branch to a scheduling word (r1 = %u)", r.st.r[1]);
    }
    { // CONT without PCNT
        Asm a; a.Cont(); a.Exit();
        auto r = Go(a, Regs({}));
        CHECK(!r.prog.Translated() && r.prog.unsupported[0].what.find("without a matching PCNT") != std::string::npos, "cont without pcnt refused");
    }
    { // KIL
        Asm a; a.Kil(); auto r = Go(a, Regs({})); CHECK(r.result == ir::RunResult::Kill, "kil");
    }
    // ---- refusals ---------------------------------------------------------------------------------
    CHECK(Refused(One(Top(0x5c58) | R(3, 1, 2) | Bit(47), Regs({})), "condition-code"), "fadd.cc");
    CHECK(Refused(One(Top(0x5c58) | R(3, 1, 2) | (u64{1} << 39), Regs({})), "minus infinity"), "fadd.rm");
    CHECK(Refused(One(Top(0x5c68) | R(3, 1, 2) | (u64{1} << 41), Regs({})), "scale"), "fmul.d2");
    CHECK(Refused(One(Top(0x5080) | R(3, 1, 0) | (u64{1} << 20), Regs({})), "not fed by a matching RRO"), "mufu sin without rro");
    CHECK(Refused(One(Top(0x5080) | R(3, 1, 0) | (u64{2} << 20), Regs({})), "EX2"), "mufu ex2");
    CHECK(Refused(One(Top(0x5b60) | R(0, 1, 2) | Bit(43) | P39(7), Regs({})), ".X"), "isetp.x");
    CHECK(Refused(One(Top(0x5c10) | R(3, 1, 2) | Bit(48) | Bit(49), Regs({})), ".PO"), "iadd.po");
    CHECK(Refused(One(Top(0x5c98) | R(3, 0, 1) | Rc(0x3), Regs({})), "lane mask"), "mov lane mask");
    CHECK(Refused(One(0xdeb8000000070000ull, Regs({})), "not translated yet"), "tex.b");
    { Asm a; a.Sync(); a.Exit(); auto r = Go(a, Regs({})); CHECK(Refused(r, "control flow"), "control-flow error carried"); }
    std::printf("shader translate: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
