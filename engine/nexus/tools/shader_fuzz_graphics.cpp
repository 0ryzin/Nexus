// SPDX-License-Identifier: GPL-3.0-or-later
// Random vertex + pixel shader pairs for the graphics differential test. Each case is a vertex
// program (two uint4 vertex inputs, a random body, three generic outputs, position (0,0,0,1) and
// point size 1) and a pixel program (the three inputs through random interpolation modes, a random
// body with exits and KIL, colours from r0..r7 to two uint render targets). Both are translated,
// optimised and emitted; the IR interpreter runs the pair (vertex outputs become pixel inputs)
// for the expected colours. tools/vk_graphics_run draws one point per case and compares.
//
//   shader_fuzz_graphics <dir | -> <cases> <seed> [preserve|lavapipe] [vp|gs|tess]
// gs: a geometry program between them (one point in, one point out: the vertex's three generic
// slots and position read through ISBERD, a random body, the slots written, OUT.EMIT);
// tess: tessellation control (one control point: copied by invocation id, a random body, levels
// 1, a patch attribute) and evaluation (isolines in point mode: two points with the same outputs,
// computed from the control point and the patch attribute by a random body). Extra files:
// case_<n>.gs.spv, or case_<n>.tcs.spv and case_<n>.tes.spv.
// writes case_<n>.vs.spv, case_<n>.fs.spv and case_<n>.gbin: u32 words of the vertex inputs (8),
// constant buffers 0 and 1 (64 each, bound to both stages), the expected render targets (8),
// what the IR defines about each (8; ir::Unspec) and whether the pixel is killed (1).
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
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
u64 AldV(u32 rd, u32 addr, u32 words, u32 vreg, bool patch = false, bool out = false) {
    return Top(0xefd8) | rd | (u64{0xFF} << 8) | (u64{addr} << 20) | (u64{words - 1} << 47) | (u64{vreg} << 39) | (u64{patch} << 31) | (u64{out} << 32) | kPT; }
u64 AstV(u32 rs, u32 addr, u32 words, u32 vreg, bool patch = false) {
    return Top(0xeff0) | rs | (u64{0xFF} << 8) | (u64{addr} << 20) | (u64{words - 1} << 47) | (u64{vreg} << 39) | (u64{patch} << 31) | kPT; }
u64 Isberd(u32 rd, u32 ra) { return Top(0xefd0) | rd | (u64{ra} << 8) | kPT; }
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
    const std::string kind = argc > 5 ? argv[5] : "vp";
    const bool gs = kind == "gs", tess = kind == "tess";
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
        if (!gs && !tess) { va.Mov32i(4, 0x3F800000); va.Emit(Ast(4, 0x6C, 1)); } // point size 1
        va.Exit();
        Header vh;
        vh.Set(0, 5, 1); vh.Set(5, 5, 3); vh.Set(10, 4, 1);
        vh.Set(192, 4, 0xF); vh.Set(196, 4, 0xF);                       // inputs 0, 1
        for (u32 i = 0; i < 3; ++i) vh.Set(432 + 4 * i, 4, 0xF);        // outputs 0..2
        vh.Set(424 + 3, 5, 0x1F);                                       // point size, position
        // ---- geometry or tessellation programs (registers r0..r11 hold the three slots; r20.. the position)
        shader_asm::Asm ga, ca, ea;
        Header gh, ch, eh;
        if (gs) {
            ga.Mov32i(30, 0); ga.Emit(Isberd(30, 30));                           // handle of vertex 0
            for (u32 k = 0; k < 3; ++k) ga.Emit(AldV(4 * k, 0x80 + 16 * k, 4, 30));
            Body(ga, 0, label, false);
            for (u32 k = 0; k < 3; ++k) ga.Emit(AstV(4 * k, 0x80 + 16 * k, 4, 0xFF));
            ga.Mov32i(20, 0); ga.Mov32i(21, 0); ga.Mov32i(22, 0); ga.Mov32i(23, 0x3F800000);
            ga.Emit(AstV(20, 0x70, 4, 0xFF));
            ga.Emit(Top(0xf6e0) | 0 | (u64{0xFF} << 8) | (u64{1} << 39) | kPT);  // OUT.EMIT
            ga.Exit();
            gh.Set(0, 5, 1); gh.Set(5, 5, 3); gh.Set(10, 4, 4);
            gh.Set(120, 4, 1); gh.Set(128, 12, 1);                               // points, one vertex
            for (u32 i = 0; i < 3; ++i) { gh.Set(192 + 4 * i, 4, 0xF); gh.Set(432 + 4 * i, 4, 0xF); }
            gh.Set(428, 4, 0xF);
        }
        if (tess) {
            ca.Emit(Top(0xf0c8) | 31 | (u64{0x11} << 20) | kPT);                // r31 = invocation id
            ca.Mov32i(30, 0); ca.Emit(Isberd(30, 30));
            for (u32 k = 0; k < 3; ++k) ca.Emit(AldV(4 * k, 0x80 + 16 * k, 4, 30));
            Body(ca, 0, label, false);
            for (u32 k = 0; k < 3; ++k) ca.Emit(AstV(4 * k, 0x80 + 16 * k, 4, 31));
            ca.Emit(AstV(12, 0x020, 1, 0xFF, true));                             // patch attribute 0.x = r12
            for (u32 r = 20; r < 24; ++r) ca.Mov32i(r, 0x3F800000);
            ca.Emit(AstV(20, 0x000, 4, 0xFF, true)); ca.Emit(AstV(20, 0x010, 2, 0xFF, true)); // levels 1
            ca.Exit();
            ch.Set(0, 5, 1); ch.Set(5, 5, 3); ch.Set(10, 4, 2); ch.Set(88, 8, 1); // one output vertex
            ea.Mov32i(30, 0); ea.Emit(Isberd(30, 30));
            for (u32 k = 0; k < 3; ++k) ea.Emit(AldV(4 * k, 0x80 + 16 * k, 4, 30));
            ea.Emit(AldV(12, 0x020, 1, 0xFF, true));
            Body(ea, 0, label, false);
            for (u32 k = 0; k < 3; ++k) ea.Emit(AstV(4 * k, 0x80 + 16 * k, 4, 0xFF));
            ea.Mov32i(20, 0); ea.Mov32i(21, 0); ea.Mov32i(22, 0); ea.Mov32i(23, 0x3F800000);
            ea.Emit(AstV(20, 0x70, 4, 0xFF));
            ea.Exit();
            eh.Set(0, 5, 1); eh.Set(5, 5, 3); eh.Set(10, 4, 3);
        }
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
        if (gs || tess) vh.Set(424 + 3, 1, 0); // no point size from the vertex stage before geometry/tessellation
        const std::vector<u64> vw = va.Finish(), fw = fa.Finish();
        const ir::Program vp = Build(vw, vh), fp = Build(fw, fh);
        ir::Program gp, cp, ep;
        if (gs) gp = Build(ga.Finish(), gh);
        if (tess) { cp = Build(ca.Finish(), ch); ep = Build(ea.Finish(), eh); }
        for (const ir::Program* q : std::initializer_list<const ir::Program*>{&vp, &fp, &gp, &cp, &ep}) {
            if ((q == &gp && !gs) || ((q == &cp || q == &ep) && !tess)) continue;
            if (!q->Translated()) { std::fprintf(stderr, "case %d not translated: %s\n", c, q->unsupported[0].what.c_str()); return 1; }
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
        // what reaches the pixel shader: the last stage's outputs
        std::map<u32, u32> last = vs.outputs;
        std::map<u32, u8> last_un = vs.out_unspec;
        auto stage = [&](const ir::Program& p, ir::ThreadState& t) {
            t.cbuf = cbuf;
            t.denormals_unspecified = t.fma_unspecified = t.minmax_zero_sign_unspecified = lavapipe;
            t.approx_unspecified = true;
            for (auto [a2, u] : last_un) t.in_unspec[a2] = u; // (per-vertex inputs: undefined bits are carried below)
            return ir::Run(p, t) == ir::RunResult::Exit;
        };
        bool middle_ok = true;
        ir::ThreadState gst, cst, est;
        if (gs) {
            gst.vertex_input = [&last](u32, u32 addr) { return last[addr]; };
            middle_ok = stage(gp, gst) && gst.emitted.size() == 1;
            if (middle_ok) { last = gst.emitted[0]; last_un = gst.out_unspec; }
        }
        if (tess && middle_ok) {
            cst.vertex_input = [&last](u32, u32 addr) { return last[addr]; };
            middle_ok = stage(cp, cst);
            if (middle_ok) {
                std::map<u32, u32> cv;
                for (auto [key, v2] : cst.vertex_outputs) cv[static_cast<u32>(key)] = v2;
                const u32 patch0 = cst.outputs[0x20 | ir::kPatchKey];
                est.vertex_input = [cv](u32, u32 addr) { auto it = cv.find(addr); return it == cv.end() ? 0u : it->second; };
                est.input = [patch0](u32 addr, u32) { return addr == (0x20 | ir::kPatchKey) ? patch0 : 0u; };
                last_un.clear();
                for (auto [a2, u] : cst.out_unspec) last_un[a2] = u; // per-vertex and patch (keyed) outputs
                middle_ok = stage(ep, est);
                if (middle_ok) { last = est.outputs; last_un = est.out_unspec; }
            }
        }
        if (!middle_ok) { ++skipped; continue; }
        for (u32 k = 0; k < 12; ++k) {
            const u32 addr = 0x80 + 4 * k, bits = last[addr];
            u8 un = last_un[addr];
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
        fs.input = [&last](u32 addr, u32 m) -> u32 {
            if ((m & 0xF) == ir::InFragCoord) return addr == 0x70 || addr == 0x74 ? 0x3F000000u : addr == 0x7C ? 0x3F800000u : 0u; // (0.5, 0.5, 0, 1/w = 1)
            return last[addr];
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
        StageInterface mi;
        mi.cbuf_binding_base = 0;     // (the middle stages read the vertex stage's bindings)
        mi.geometry_input_vertices = 1;
        mi.tess_domain = 0; mi.tess_points = true;
        SpirvResult gspv, cspv, espv;
        if (gs) { ir::Program o = gp; ir::Optimize(o, ir::LiveAtExit{}); gspv = EmitSpirv(o, SpirvStage::Geometry, dm, &mi); }
        if (tess) {
            ir::Program o = cp; ir::Optimize(o, ir::LiveAtExit{}); cspv = EmitSpirv(o, SpirvStage::TessControl, dm, &mi);
            ir::Program e2 = ep; ir::Optimize(e2, ir::LiveAtExit{}); espv = EmitSpirv(e2, SpirvStage::TessEval, dm, &mi);
        }
        for (const SpirvResult* r : {&gspv, &cspv, &espv}) {
            if (r->words.empty() && r->error.empty()) continue;
            const std::string e = r->error.empty() ? CheckSpirvStructure(r->words) : r->error;
            if (!e.empty()) { std::fprintf(stderr, "case %d: %s\n", c, e.c_str()); return 1; }
        }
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
            !Write(base + ".gbin", bin.data(), bin.size() * 4) || (gs && !Write(base + ".gs.spv", gspv.words.data(), gspv.words.size() * 4)) ||
            (tess && (!Write(base + ".tcs.spv", cspv.words.data(), cspv.words.size() * 4) || !Write(base + ".tes.spv", espv.words.data(), espv.words.size() * 4)))) {
            std::fprintf(stderr, "cannot write %s\n", base.c_str());
            return 1;
        }
    }
    std::printf("shader_fuzz_graphics: %d vertex+pixel cases %s (%d killed), %d skipped (undefined control flow), %lu colour components not compared\n",
                written, dir == "-" ? "checked" : "written", killed, skipped, not_compared);
    return 0;
}
