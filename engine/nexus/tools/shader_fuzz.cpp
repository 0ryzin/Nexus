// SPDX-License-Identifier: GPL-3.0-or-later
// Random Maxwell programs for the SPIR-V differential test. Each case is assembled from the
// instructions NEXUS translates (with random modifiers, guard predicates and if/else regions),
// translated, run on the IR interpreter (the expected result) and emitted as SPIR-V. A Vulkan
// runner (tools/vk_shader_run.cpp) executes the modules, on lavapipe in CI, and compares.
//
//   shader_fuzz <out dir | -> <cases> <seed> [preserve|flush|lavapipe]
// The mode selects the modules' denormal request and the interpreter's behaviour: preserve and
// flush request that behaviour; lavapipe requests nothing, and what lavapipe does inconsistently
// is left undefined: operations reading or producing denormals (flushed at run time, kept by its
// constant folding) and FFMA results (fused or not, case by case). Those values, and what
// depends on them, are not compared there.
// The expected result is the unoptimised program's; the optimised program must give the same
// result in the interpreter (checked here) and is the one emitted, so the GPU run covers both.
// With "-" no files are written (the optimiser check alone, used by ctest).
// writes case_<n>.spv and case_<n>.bin: u32 words of the initial state (265), constant buffer 0
// and 1 (64 words each), the expected state (265), and for each of those 265 words what the IR
// defines (ir::Unspec: exact, any NaN, or not compared). Cases whose control flow depends on
// undefined bits are skipped and counted.
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "../tests/shader_asm.h"
#include "gpu/shader/ir_interp.h"
#include "gpu/shader/opt.h"
#include "gpu/shader/spirv.h"
#include "gpu/shader/translate.h"

using namespace nexus::gpu::shader;
using nexus::u32;
using nexus::u64;

namespace {

std::mt19937_64 rng;
u32 Rand(u32 n) { return static_cast<u32>(rng() % n); }
bool Coin(u32 percent) { return Rand(100) < percent; }
u64 Top(u32 t) { return u64{t} << 48; }
u64 Bit(unsigned b) { return u64{1} << b; }

constexpr u32 kRegs = 12; // r0..r11 (RZ sometimes)
u32 Reg() { return Coin(5) ? 255 : Rand(kRegs); }
u32 Pred() { return Coin(15) ? 7 : Rand(7); }

float RandFloat() {
    static const float special[] = {0.0f, -0.0f, 1.0f, -1.0f, 0.5f, 2.0f, 1e30f, -1e30f,
                                    std::bit_cast<float>(0x7F800000u), std::bit_cast<float>(0xFF800000u), std::bit_cast<float>(0x7FC00000u)};
    if (Coin(20)) return special[Rand(sizeof special / sizeof special[0])];
    // (-100, 100) from 53 random bits; defined bit for bit on every platform, unlike
    // std::uniform_real_distribution, so a case seen in CI can be rebuilt anywhere
    const double unit = static_cast<double>(rng() >> 11) * 0x1.0p-53;
    return static_cast<float>(unit * 200.0 - 100.0);
}
u32 RandWord() { return Coin(60) ? std::bit_cast<u32>(RandFloat()) : Coin(50) ? Rand(64) - 32 : static_cast<u32>(rng()); }

u64 Guard() { return Coin(20) ? (u64{Rand(7)} << 16) | (Coin(50) ? Bit(19) : 0) : u64{7} << 16; }
u64 R3(u32 rd, u32 ra, u32 rb) { return rd | (u64{ra} << 8) | (u64{rb} << 20) | Guard(); }

// Second operand of a two-source form; returns the form bits to OR into the top.
u64 SrcB(u32 reg_top, u32 cb_top, u32 imm_top, bool is_float, u64& top) {
    const u32 f = Rand(3);
    if (f == 0) { top = Top(reg_top); return u64{Reg()} << 20; }
    if (f == 1) { top = Top(cb_top); return (u64{Rand(2)} << 34) | (u64{Rand(64)} << 20); }
    top = Top(imm_top);
    const u32 v = is_float ? std::bit_cast<u32>(RandFloat()) >> 12 : static_cast<u32>(Rand(1u << 20));
    return (u64{v & 0x7FFFF} << 20) | ((v >> 19) & 1 ? Bit(56) : 0);
}

u64 RandInsn() {
    u64 top = 0, w = 0;
    switch (Rand(16)) {
    case 0: // FADD
        w = SrcB(0x5c58, 0x4c58, 0x3858, true, top) | Reg() | (u64{Reg()} << 8) | Guard();
        for (unsigned b : {45u, 46u, 48u, 49u, 50u}) if (Coin(25)) w |= Bit(b);
        return top | w;
    case 1: { // FADD32I
        w = Top(0x0800) | Reg() | (u64{Reg()} << 8) | (u64{std::bit_cast<u32>(RandFloat())} << 20) | Guard();
        for (unsigned b : {53u, 54u, 56u, 57u}) if (Coin(25)) w |= Bit(b);
        return w;
    }
    case 2: // FMUL
        w = SrcB(0x5c68, 0x4c68, 0x3868, true, top) | Reg() | (u64{Reg()} << 8) | Guard();
        for (unsigned b : {48u, 50u}) if (Coin(25)) w |= Bit(b);
        return top | w;
    case 3: return Top(0x1e00) | Reg() | (u64{Reg()} << 8) | (u64{std::bit_cast<u32>(RandFloat())} << 20) | Guard() | (Coin(25) ? Bit(55) : 0);
    case 4: { // FFMA in four forms
        const u32 f = Rand(4);
        const u32 tops[] = {0x5980, 0x4980, 0x3280, 0x5180};
        w = Top(tops[f]) | Reg() | (u64{Reg()} << 8) | Guard();
        if (f == 0) w |= (u64{Reg()} << 20) | (u64{Reg()} << 39);
        if (f == 1 || f == 3) w |= (u64{Rand(2)} << 34) | (u64{Rand(64)} << 20) | (u64{Reg()} << 39);
        if (f == 2) { const u32 v = std::bit_cast<u32>(RandFloat()) >> 12; w |= (u64{v & 0x7FFFF} << 20) | ((v >> 19) & 1 ? Bit(56) : 0) | (u64{Reg()} << 39); }
        for (unsigned b : {48u, 49u, 50u}) if (Coin(25)) w |= Bit(b);
        return w;
    }
    case 5: { // FFMA32I
        w = Top(0x0c00) | Reg() | (u64{Reg()} << 8) | (u64{std::bit_cast<u32>(RandFloat())} << 20) | Guard();
        for (unsigned b : {55u, 56u, 57u}) if (Coin(25)) w |= Bit(b);
        return w;
    }
    case 6: // FMNMX
        w = SrcB(0x5c60, 0x4c60, 0x3860, true, top) | Reg() | (u64{Reg()} << 8) | Guard() | (u64{Pred()} << 39) | (Coin(50) ? Bit(42) : 0);
        for (unsigned b : {45u, 46u, 48u, 49u}) if (Coin(25)) w |= Bit(b);
        return top | w;
    case 7: // FSETP
        w = SrcB(0x5bb0, 0x4bb0, 0x36b0, true, top) | (u64{Rand(7)} << 3) | Rand(8) | (u64{Reg()} << 8) | Guard() |
            (u64{Rand(16)} << 48) | (u64{Rand(3)} << 45) | (u64{Pred()} << 39) | (Coin(30) ? Bit(42) : 0);
        for (unsigned b : {6u, 7u, 43u, 44u}) if (Coin(25)) w |= Bit(b);
        return top | w;
    case 8: // ISETP
        return (SrcB(0x5b60, 0x4b60, 0x3660, false, top) | (u64{Rand(7)} << 3) | Rand(8) | (u64{Reg()} << 8) | Guard() |
                (u64{Rand(8)} << 49) | (u64{Rand(2)} << 48) | (u64{Rand(3)} << 45) | (u64{Pred()} << 39) | (Coin(30) ? Bit(42) : 0)) | top;
    case 9: // IADD
        w = SrcB(0x5c10, 0x4c10, 0x3810, false, top) | Reg() | (u64{Reg()} << 8) | Guard();
        if (Coin(30)) w |= Bit(Coin(50) ? 48 : 49);
        return top | w;
    case 10: return Top(0x1c00) | Reg() | (u64{Reg()} << 8) | (u64{static_cast<u32>(rng())} << 20) | Guard() | (Coin(25) ? Bit(56) : 0);
    case 11: return SrcB(0x5c98, 0x4c98, 0x3898, false, top) | Reg() | (u64{0xF} << 39) | Guard() | top;
    case 12: return Top(0x0100) | Reg() | (u64{0xF} << 12) | (u64{RandWord()} << 20) | Guard();
    case 13: return SrcB(0x5ca0, 0x4ca0, 0x38a0, false, top) | Reg() | (u64{Reg()} << 8) | Guard() | (u64{Pred()} << 39) | (Coin(50) ? Bit(42) : 0) | top;
    case 14: return Top(0x0400) | Reg() | (u64{Reg()} << 8) | (u64{static_cast<u32>(rng())} << 20) | Guard() | (u64{Rand(4)} << 53) |
                    (Coin(25) ? Bit(55) : 0) | (Coin(25) ? Bit(56) : 0);
    default: return 0x50b0000000070f00ull; // NOP
    }
}

void Body(shader_asm::Asm& a, int depth, int& label) {
    const int n = 2 + Rand(6);
    for (int k = 0; k < n; ++k) {
        if (depth < 2 && Coin(15)) { // if / else
            const std::string j = "j" + std::to_string(label++), e = "e" + std::to_string(label++);
            a.Ssy(j);
            a.Bra(e, Rand(7), Coin(50));
            Body(a, depth + 1, label);
            a.Sync();
            a.Label(e);
            Body(a, depth + 1, label);
            a.Sync();
            a.Label(j);
        } else if (Coin(3)) {
            a.Exit(Rand(7), Coin(50));
        } else {
            a.Emit(RandInsn());
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 4) { std::fprintf(stderr, "usage: shader_fuzz <dir> <cases> <seed>\n"); return 2; }
    const std::string dir = argv[1];
    const int cases = std::atoi(argv[2]);
    rng.seed(std::strtoull(argv[3], nullptr, 0));
    const std::string mode = argc > 4 ? argv[4] : "preserve";
    const bool flush = mode == "flush";
    const DenormMode dm = mode == "preserve" ? DenormMode::Preserve : mode == "flush" ? DenormMode::Flush : DenormMode::Unspecified;
    const bool fma_loose = mode == "lavapipe";
    int written = 0, refused = 0;
    unsigned long forwarded = 0, dead = 0, not_compared = 0;
    int undecidable = 0;
    for (int c = 0; c < cases; ++c) {
        shader_asm::Asm a;
        int label = 0;
        Body(a, 0, label);
        a.Exit();
        const auto w = a.Finish();
        auto read = [&w](u32 o, u64& v) { if (o / 8 >= w.size()) return false; v = w[o / 8]; return true; };
        const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(w.size() * 8)), read);
        if (!p.Translated()) { // the generator should only produce translatable programs
            std::fprintf(stderr, "case %d not translated: %s\n", c, p.unsupported[0].what.c_str());
            ++refused;
            continue;
        }
        std::vector<u32> init(265), cb(128);
        for (u32 k = 0; k < kRegs; ++k) init[k] = RandWord();
        for (u32 k = 0; k < 7; ++k) init[256 + k] = Rand(2);
        for (u32& x : cb) x = RandWord();
        ir::ThreadState s;
        for (u32 k = 0; k < 256; ++k) s.r[k] = init[k];
        for (u32 k = 0; k < 8; ++k) s.p[k] = init[256 + k];
        s.flush_denormals = flush;
        s.fma_unspecified = fma_loose;
        s.denormals_unspecified = mode == "lavapipe";
        s.minmax_zero_sign_unspecified = mode == "lavapipe";
        s.cbuf = [&cb](u32 i, u32 o) { return i < 2 && o < 256 ? cb[i * 64 + o / 4] : 0u; };
        ir::ThreadState s_opt = s;
        const ir::ThreadState init_state = s;
        const ir::RunResult rr = ir::Run(p, s);
        if (rr == ir::RunResult::Undecidable) { ++undecidable; continue; }
        ir::Program po = p;
        const ir::OptStats os = ir::Optimize(po, ir::LiveAtExit::All());
        forwarded += os.forwarded; dead += os.dead_writes + os.dead_values;
        const ir::RunResult ro = ir::Run(po, s_opt);
        if (ro != rr || std::memcmp(s.r, s_opt.r, sizeof s.r) != 0 || std::memcmp(s.p, s_opt.p, sizeof s.p) != 0) {
            std::fprintf(stderr, "case %d: the optimised program differs\n%s\n--- optimised:\n%s", c, ir::Dump(p).c_str(), ir::Dump(po).c_str());
            return 1;
        }
        std::vector<u32> expect(265);
        for (u32 k = 0; k < 256; ++k) expect[k] = s.r[k];
        for (u32 k = 0; k < 8; ++k) expect[256 + k] = s.p[k];
        expect[264] = rr == ir::RunResult::Kill ? 2 : 1;
        std::vector<u32> defined(265, ir::Exact);
        for (u32 k = 0; k < 256; ++k) { defined[k] = s.r_unspec[k]; if (s.r_unspec[k] == ir::Arbitrary) ++not_compared; }
        for (u32 k = 0; k < 8; ++k) { defined[256 + k] = s.p_unspec[k]; if (s.p_unspec[k] == ir::Arbitrary) ++not_compared; }
        { // only some outputs live at exit: those must still match
            ir::LiveAtExit live;
            for (u32 k = 0; k < kRegs; ++k) live.regs[k] = Coin(30);
            for (u32 k = 0; k < 7; ++k) live.preds[k] = Coin(30);
            ir::Program pl = p;
            const ir::OptStats ls = ir::Optimize(pl, live);
            dead += ls.dead_writes;
            ir::ThreadState s_live = init_state;
            const ir::RunResult rl = ir::Run(pl, s_live);
            bool same = rl == rr;
            for (u32 k = 0; k < kRegs; ++k) same &= !live.regs[k] || s_live.r[k] == s.r[k];
            for (u32 k = 0; k < 7; ++k) same &= !live.preds[k] || s_live.p[k] == s.p[k];
            if (!same) {
                std::fprintf(stderr, "case %d: optimised with partial liveness differs\n%s\n--- optimised:\n%s", c, ir::Dump(p).c_str(), ir::Dump(pl).c_str());
                return 1;
            }
        }
        if (const char* d = std::getenv("NEXUS_FUZZ_DUMP"); d && std::atoi(d) == c) { // one case in detail
            std::printf("case %d words:", c);
            for (u64 x : w) std::printf(" 0x%016llx", static_cast<unsigned long long>(x));
            std::printf("\ninit:");
            for (u32 k = 0; k < kRegs; ++k) std::printf(" r%u=%08x", k, init[k]);
            for (u32 k = 0; k < 7; ++k) std::printf(" p%u=%u", k, init[256 + k]);
            std::printf("\ncbuf:");
            for (u32 x : cb) std::printf(" %08x", x);
            std::printf("\n%s--- optimised:\n%s", ir::Dump(p).c_str(), ir::Dump(po).c_str());
            ir::ThreadState t = init_state; // the optimised program's values, FFMA operands in detail
            std::vector<u32> val(po.insts.size());
            t.trace = [&](u32 id, u32 bits) {
                val[id] = bits;
                const ir::Inst& in = po.insts[id];
                std::printf("trace %%%u = %s(", id, ir::OpcodeName(in.op));
                for (nexus::u8 k = 0; k < in.nargs; ++k) std::printf("%s%08x", k ? ", " : "", val[in.args[k]]);
                std::printf(") = %08x\n", bits);
            };
            ir::Run(po, t);
        }
        const SpirvResult spv = EmitSpirv(po, SpirvStage::TestCompute, dm);
        const std::string err = spv.error.empty() ? CheckSpirvStructure(spv.words) : spv.error;
        if (!err.empty()) { std::fprintf(stderr, "case %d: %s\n", c, err.c_str()); return 1; }
        if (dir == "-") { ++written; continue; }
        const std::string base = dir + "/case_" + std::to_string(c);
        FILE* f = std::fopen((base + ".spv").c_str(), "wb");
        FILE* g = std::fopen((base + ".bin").c_str(), "wb");
        if (!f || !g) { std::fprintf(stderr, "cannot write %s\n", base.c_str()); return 1; }
        std::fwrite(spv.words.data(), 4, spv.words.size(), f);
        std::fwrite(init.data(), 4, init.size(), g);
        std::fwrite(cb.data(), 4, cb.size(), g);
        std::fwrite(expect.data(), 4, expect.size(), g);
        std::fwrite(defined.data(), 4, defined.size(), g);
        std::fclose(f);
        std::fclose(g);
        ++written;
    }
    std::printf("shader_fuzz: %d cases %s, %d not translated, %d skipped (control flow on undefined bits), %lu registers/predicates"
                " left undefined (NaN bits, sign of min/max of +0 and -0; lavapipe mode: FFMA, denormals, sign of zero from min/max); optimiser: %lu reads forwarded, %lu writes and values removed, results unchanged\n",
                written, dir == "-" ? "checked" : "written", refused, undecidable, not_compared, forwarded, dead);
    return refused != 0;
}
