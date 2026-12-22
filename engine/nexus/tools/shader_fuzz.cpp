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

#include "shader_fuzz_gen.h"

using namespace shader_fuzz_gen;


int main(int argc, char** argv) {
    if (argc < 4) { std::fprintf(stderr, "usage: shader_fuzz <dir> <cases> <seed>\n"); return 2; }
    g_compute = true; // local memory (64 bytes) and S2R thread/block indices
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
        const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(w.size() * 8)), read, 64);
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
        s.approx_unspecified = true; // MUFU-like functions are approximate on every GPU
        s.cbuf = [&cb](u32 i, u32 o) { return i < 2 && o < 256 ? cb[i * 64 + o / 4] : 0u; };
        // global memory: each run on its own copy
        std::vector<u32> gmem_init(kGlobalWords);
        for (u32& x : gmem_init) x = RandWord();
        auto attach = [](ir::ThreadState& t, std::vector<u32>& m) {
            t.global_read = [&m](u64 a, u32& v) { if (a < kGlobalBase || a >= kGlobalBase + 4 * kGlobalWords) return false; v = m[(a - kGlobalBase) / 4]; return true; };
            t.global_write = [&m](u64 a, u32 v) { if (a < kGlobalBase || a >= kGlobalBase + 4 * kGlobalWords) return false; m[(a - kGlobalBase) / 4] = v; return true; };
        };
        std::vector<u32> gmem = gmem_init, gmem_opt = gmem_init, gmem_live = gmem_init;
        ir::ThreadState s_opt = s;
        const ir::ThreadState init_state = s;
        attach(s, gmem);
        attach(s_opt, gmem_opt);
        const ir::RunResult rr = ir::Run(p, s);
        if (rr == ir::RunResult::Undecidable) { ++undecidable; continue; }
        ir::Program po = p;
        const ir::OptStats os = ir::Optimize(po, ir::LiveAtExit::All());
        forwarded += os.forwarded; dead += os.dead_writes + os.dead_values;
        const ir::RunResult ro = ir::Run(po, s_opt);
        if (ro != rr || std::memcmp(s.r, s_opt.r, sizeof s.r) != 0 || std::memcmp(s.p, s_opt.p, 8 * sizeof s.p[0]) != 0 || gmem != gmem_opt) {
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
            attach(s_live, gmem_live);
            const ir::RunResult rl = ir::Run(pl, s_live);
            bool same = rl == rr && gmem_live == gmem;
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
        // global memory: initial, expected, defined (0 exact, 2 not compared)
        std::vector<u32> gdef(kGlobalWords, ir::Exact);
        for (u32 k = 0; k < kGlobalWords; ++k) {
            auto it = s.global_unspec.find(kGlobalBase + 4 * k);
            if (s.global_all_unspec || (it != s.global_unspec.end() && it->second)) gdef[k] = ir::Arbitrary;
        }
        std::fwrite(gmem_init.data(), 4, gmem_init.size(), g);
        std::fwrite(gmem.data(), 4, gmem.size(), g);
        std::fwrite(gdef.data(), 4, gdef.size(), g);
        std::fclose(f);
        std::fclose(g);
        ++written;
    }
    std::printf("shader_fuzz: %d cases %s, %d not translated, %d skipped (control flow on undefined bits), %lu registers/predicates"
                " left undefined (NaN bits, sign of min/max of +0 and -0; lavapipe mode: FFMA, denormals, sign of zero from min/max); optimiser: %lu reads forwarded, %lu writes and values removed, results unchanged\n",
                written, dir == "-" ? "checked" : "written", refused, undecidable, not_compared, forwarded, dead);
    return refused != 0;
}
