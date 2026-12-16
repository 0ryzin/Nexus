// SPDX-License-Identifier: GPL-3.0-or-later
// Random vertex + pixel shader pairs for the graphics differential test. Each case is a vertex
// program (two uint4 vertex inputs, a random body, three generic outputs, position (0,0,0,1) and
// point size 1) and a pixel program (the three inputs through random interpolation modes, a random
// body with exits and KIL, colours from r0..r7 to two uint render targets). Both are translated,
// optimised and emitted; the IR interpreter runs the pair (vertex outputs become pixel inputs)
// for the expected colours. tools/vk_graphics_run draws one point per case and compares.
//
//   shader_fuzz_graphics <dir | -> <cases> <seed> [preserve|lavapipe]
// writes case_<n>.vs.spv, case_<n>.fs.spv and case_<n>.gbin: u32 words of the vertex inputs (8),
// constant buffers 0 and 1 (64 each, bound to both stages), the expected render targets (8),
// what the IR defines about each (8; ir::Unspec) and whether the pixel is killed (1).
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "gpu/shader/ir_interp.h"
#include "gpu/shader/opt.h"
#include "gpu/shader/spirv.h"
#include "gpu/shader/translate.h"
#include "shader_fuzz_gen.h"

using namespace nexus::gpu::shader;
using namespace shader_fuzz_gen;
using nexus::u8;

namespace {

constexpr u64 kPT = u64{7} << 16;
u64 Ald(u32 rd, u32 addr, u32 words) { return Top(0xefd8) | rd | (u64{0xFF} << 8) | (u64{addr} << 20) | (u64{words - 1} << 47) | (u64{0xFF} << 39) | kPT; }
u64 Ast(u32 rs, u32 addr, u32 words) { return Top(0xeff0) | rs | (u64{0xFF} << 8) | (u64{addr} << 20) | (u64{words - 1} << 47) | (u64{0xFF} << 39) | kPT; }
u64 Ipa(u32 rd, u32 addr, u32 mode) { return Top(0xe000) | rd | (u64{0xFF} << 8) | (u64{addr} << 28) | (u64{0xFF} << 20) | (u64{0xFF} << 39) | (u64{mode} << 54) | (u64{7} << 47) | kPT; }

struct Header {
    u32 w[20] = {};
    void Set(u32 bit, u32 width, u32 v) { for (u32 k = 0; k < width; ++k) { const u32 b = bit + k; w[b / 32] = (w[b / 32] & ~(1u << (b % 32))) | (((v >> k) & 1) << (b % 32)); } }
};

ir::Program Build(const std::vector<u64>& w, const Header& h) {
    auto read = [&w](u32 o, u64& v) { if (o / 8 >= w.size()) return false; v = w[o / 8]; return true; };
    ShaderHeader sh;
    ParseShaderHeader(h.w, sh);
    return Translate(BuildCfg(read, 8, static_cast<u32>(w.size() * 8)), read, sh);
}

bool Write(const std::string& path, const void* data, size_t bytes) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    std::fwrite(data, 1, bytes, f);
    std::fclose(f);
    return true;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 4) { std::fprintf(stderr, "usage: shader_fuzz_graphics <dir|-> <cases> <seed> [preserve|lavapipe]\n"); return 2; }
    const std::string dir = argv[1];
    const int cases = std::atoi(argv[2]);
    rng.seed(std::strtoull(argv[3], nullptr, 0));
    const std::string mode = argc > 4 ? argv[4] : "preserve";
    const bool lavapipe = mode == "lavapipe";
    const DenormMode dm = lavapipe ? DenormMode::Unspecified : DenormMode::Preserve;
    int written = 0, skipped = 0, killed = 0;
    unsigned long not_compared = 0;
    for (int c = 0; c < cases; ++c) {
        // ---- vertex program
        shader_asm::Asm va;
        int label = 0;
        va.Emit(Ald(0, 0x80, 4));
        va.Emit(Ald(4, 0x90, 4));
        Body(va, 0, label, false);
        va.Emit(Ast(0, 0x80, 4));
        va.Emit(Ast(4, 0x90, 4));
        va.Emit(Ast(8, 0xA0, 4));
        va.Mov32i(0, 0); va.Mov32i(1, 0); va.Mov32i(2, 0); va.Mov32i(3, 0x3F800000); // position (0, 0, 0, 1)
        va.Emit(Ast(0, 0x70, 4));
        va.Mov32i(4, 0x3F800000);
        va.Emit(Ast(4, 0x6C, 1)); // point size 1
        va.Exit();
        Header vh;
        vh.Set(0, 5, 1); vh.Set(5, 5, 3); vh.Set(10, 4, 1);
        vh.Set(192, 4, 0xF); vh.Set(196, 4, 0xF);                       // inputs 0, 1
        for (u32 i = 0; i < 3; ++i) vh.Set(432 + 4 * i, 4, 0xF);        // outputs 0..2
        vh.Set(424 + 3, 5, 0x1F);                                       // point size, position
        // ---- pixel program
        shader_asm::Asm fa;
        u32 modes[3];
        for (u32 slot = 0; slot < 3; ++slot) modes[slot] = 1 + Rand(3); // constant, perspective, screen-linear
        for (u32 k = 0; k < 12; ++k) fa.Emit(Ipa(k, 0x80 + 4 * k, 0)); // pass
        if (Coin(20)) fa.Kil(Rand(7), Coin(50));
        Body(fa, 0, label, true);
        fa.Exit();
        Header fh;
        fh.Set(0, 5, 2); fh.Set(5, 5, 3); fh.Set(10, 4, 5);
        for (u32 slot = 0; slot < 3; ++slot) for (u32 k = 0; k < 4; ++k) fh.Set(192 + 8 * slot + 2 * k, 2, modes[slot]);
        fh.Set(576, 4, 0xF); fh.Set(580, 4, 0xF);                       // render targets 0, 1
        const std::vector<u64> vw = va.Finish(), fw = fa.Finish();
        const ir::Program vp = Build(vw, vh), fp = Build(fw, fh);
        if (!vp.Translated() || !fp.Translated()) {
            std::fprintf(stderr, "case %d not translated: %s\n", c, (!vp.Translated() ? vp : fp).unsupported[0].what.c_str());
            return 1;
        }
        // ---- data
        std::vector<u32> vin(8), cb(128);
        for (u32& x : vin) x = RandWord();
        for (u32& x : cb) x = RandWord();
        auto cbuf = [&cb](u32 i, u32 o) { return i < 2 && o < 256 ? cb[i * 64 + o / 4] : 0u; };
        // ---- expected: vertex, then pixel
        ir::ThreadState vs;
        vs.cbuf = cbuf;
        vs.denormals_unspecified = vs.fma_unspecified = vs.minmax_zero_sign_unspecified = lavapipe;
        vs.approx_unspecified = true;
        vs.input = [&vin](u32 addr, u32) { return addr >= 0x80 && addr < 0xA0 ? vin[(addr - 0x80) / 4] : 0u; };
        ir::ThreadState fs;
        fs.cbuf = cbuf;
        fs.denormals_unspecified = fs.fma_unspecified = fs.minmax_zero_sign_unspecified = lavapipe;
        fs.approx_unspecified = true;
        const ir::ThreadState vs_init = vs;
        if (ir::Run(vp, vs) != ir::RunResult::Exit) { ++skipped; continue; }
        for (u32 k = 0; k < 12; ++k) {
            const u32 addr = 0x80 + 4 * k, bits = vs.outputs[addr];
            u8 un = vs.out_unspec[addr];
            const bool interpolated = modes[k / 4] != 1;
            const bool nan = (bits & 0x7FFFFFFFu) > 0x7F800000u, denormal = (bits & 0x7F800000u) == 0 && (bits & 0x7FFFFFu);
            // interpolation keeps a NaN a NaN but not its bits; lavapipe's denormal handling is its own
            if (interpolated && nan) un = std::max<u8>(un, ir::AnyNaN);
            if (interpolated && denormal && lavapipe) un = ir::Arbitrary;
            if (interpolated && un == ir::AnyNaN && !nan) un = ir::Arbitrary;
            // interpolation does not keep the sign of a zero (lavapipe turned -0 into +0, seed 1
            // case 28; Vulkan does not define it)
            if (interpolated && (bits & 0x7FFFFFFFu) == 0) un = ir::Arbitrary;
            fs.in_unspec[addr] = un;
        }
        fs.input = [&vs](u32 addr, u32 m) -> u32 {
            if ((m & 0xF) == ir::InFragCoord) return addr == 0x70 || addr == 0x74 ? 0x3F000000u : addr == 0x7C ? 0x3F800000u : 0u; // (0.5, 0.5, 0, 1/w = 1)
            return vs.outputs[addr];
        };
        const ir::ThreadState fs_init = fs;
        const ir::RunResult fr = ir::Run(fp, fs);
        if (fr == ir::RunResult::Undecidable) { ++skipped; continue; }
        std::vector<u32> expect(8), defined(8);
        for (u32 k = 0; k < 8; ++k) { expect[k] = fs.r[k]; defined[k] = fs.r_unspec[k]; not_compared += fs.r_unspec[k] == ir::Arbitrary; }
        const u32 kill = fr == ir::RunResult::Kill;
        killed += kill;
        // ---- optimise (checked against the unoptimised programs) and emit
        ir::Program vpo = vp, fpo = fp;
        ir::Optimize(vpo, ir::LiveAtExit{});
        ir::LiveAtExit fl;
        for (u32 k = 0; k < 8; ++k) fl.regs[k] = true;
        ir::Optimize(fpo, fl);
        {
            ir::ThreadState a = vs_init, b = fs_init; // the same starting states
            if (ir::Run(vpo, a) != ir::RunResult::Exit || a.outputs != vs.outputs || ir::Run(fpo, b) != fr ||
                (!kill && std::memcmp(b.r, fs.r, 8 * 4) != 0)) {
                std::fprintf(stderr, "case %d: the optimised programs differ\n", c);
                return 1;
            }
        }
        StageInterface vi, fi;
        vi.vertex_input.fill(AttrType::Uint);
        fi.color_output.fill(AttrType::Uint);
        vi.cbuf_binding_base = 0;
        fi.cbuf_binding_base = 8;
        const SpirvResult vspv = EmitSpirv(vpo, SpirvStage::Vertex, dm, &vi), fspv = EmitSpirv(fpo, SpirvStage::Fragment, dm, &fi);
        for (const SpirvResult* r : {&vspv, &fspv}) {
            const std::string e = r->error.empty() ? CheckSpirvStructure(r->words) : r->error;
            if (!e.empty()) { std::fprintf(stderr, "case %d: %s\n", c, e.c_str()); return 1; }
        }
        ++written;
        if (dir == "-") continue;
        const std::string base = dir + "/case_" + std::to_string(c);
        std::vector<u32> bin = vin;
        bin.insert(bin.end(), cb.begin(), cb.end());
        bin.insert(bin.end(), expect.begin(), expect.end());
        bin.insert(bin.end(), defined.begin(), defined.end());
        bin.push_back(kill);
        if (!Write(base + ".vs.spv", vspv.words.data(), vspv.words.size() * 4) || !Write(base + ".fs.spv", fspv.words.data(), fspv.words.size() * 4) ||
            !Write(base + ".gbin", bin.data(), bin.size() * 4)) {
            std::fprintf(stderr, "cannot write %s\n", base.c_str());
            return 1;
        }
    }
    std::printf("shader_fuzz_graphics: %d vertex+pixel cases %s (%d killed), %d skipped (undefined control flow), %lu colour components not compared\n",
                written, dir == "-" ? "checked" : "written", killed, skipped, not_compared);
    return 0;
}
