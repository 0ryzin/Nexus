// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader compiler, graphics stages: vertex and pixel programs with shader program headers
// (attribute loads and stores, interpolation, constant buffers, colour outputs, KIL), run on the
// IR interpreter against values computed here, emitted as vertex and fragment SPIR-V (structure
// checked; written out with NEXUS_SPIRV_OUT for spirv-val in CI), and the interfaces NEXUS does
// not handle yet refused by name. NEXUS_DUMP_WORDS=1 prints the words for envydis.
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "gpu/shader/ir_interp.h"
#include "gpu/shader/opt.h"
#include "gpu/shader/spirv.h"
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
static constexpr u64 PT = u64{7} << 16;
static u64 Bit(unsigned b) { return u64{1} << b; }
// ALD/AST: rd, no index (RZ), address, words, no vertex register (RZ)
static u64 Ald(u32 rd, u32 addr, u32 words) { return Top(0xefd8) | rd | (u64{0xFF} << 8) | (u64{addr} << 20) | (u64{words - 1} << 47) | (u64{0xFF} << 39) | PT; }
static u64 Ast(u32 rs, u32 addr, u32 words) { return Top(0xeff0) | rs | (u64{0xFF} << 8) | (u64{addr} << 20) | (u64{words - 1} << 47) | (u64{0xFF} << 39) | PT; }
// IPA: rd, address, mode (0 pass, 1 multiply, 2 constant), multiplier register
static u64 Ipa(u32 rd, u32 addr, u32 mode, u32 rb = 0xFF) {
    return Top(0xe000) | rd | (u64{0xFF} << 8) | (u64{addr} << 28) | (u64{rb} << 20) | (u64{0xFF} << 39) | (u64{mode} << 54) | (u64{7} << 47) | PT;
}
// LDC: rd, index register, constant buffer, signed offset, size (4 = 32 bits, 5 = 64 bits)
static u64 Ldc(u32 rd, u32 ra, u32 cb, int off, u32 size = 4) {
    return Top(0xef90) | rd | (u64{ra} << 8) | (u64{static_cast<u32>(off) & 0xFFFF} << 20) | (u64{cb} << 36) | (u64{size} << 48) | PT;
}
static u64 Fmul(u32 rd, u32 ra, u32 rb) { return Top(0x5c68) | rd | (u64{ra} << 8) | (u64{rb} << 20) | PT; }
static u64 Rcp(u32 rd, u32 ra) { return Top(0x5080) | rd | (u64{ra} << 8) | (u64{4} << 20) | PT; }
static u64 Iadd(u32 rd, u32 ra, u32 rb) { return Top(0x5c10) | rd | (u64{ra} << 8) | (u64{rb} << 20) | PT; }

struct Header {
    u32 w[20] = {};
    void Set(u32 bit, u32 width, u32 v) { for (u32 k = 0; k < width; ++k) { const u32 b = bit + k; w[b / 32] = (w[b / 32] & ~(1u << (b % 32))) | (((v >> k) & 1) << (b % 32)); } }
};
static Header VertexHeader(u32 in_slots, u32 out_slots, bool position) {
    Header h;
    h.Set(0, 5, 1); h.Set(5, 5, 3); h.Set(10, 4, 1);
    for (u32 i = 0; i < 32; ++i) if (in_slots >> i & 1) h.Set(192 + 4 * i, 4, 0xF);
    for (u32 i = 0; i < 32; ++i) if (out_slots >> i & 1) h.Set(432 + 4 * i, 4, 0xF);
    if (position) h.Set(424 + 4, 4, 0xF);
    return h;
}
static Header PixelHeader(u32 slot_modes /* 2 bits per slot (all four components) */, u32 targets) {
    Header h;
    h.Set(0, 5, 2); h.Set(5, 5, 3); h.Set(10, 4, 5);
    for (u32 i = 0; i < 8; ++i) { const u32 m = slot_modes >> (2 * i) & 3; for (u32 c = 0; c < 4; ++c) h.Set(192 + 8 * i + 2 * c, 2, m); }
    for (u32 t = 0; t < 8; ++t) if (targets >> t & 1) h.Set(576 + 4 * t, 4, 0xF);
    return h;
}

static bool g_dump = std::getenv("NEXUS_DUMP_WORDS") != nullptr;

static ir::Program Build(Asm& a, const Header& h) {
    const auto w = a.Finish();
    if (g_dump) { for (u64 x : w) std::printf("0x%016llx ", static_cast<unsigned long long>(x)); std::printf("\n"); }
    auto read = [w](u32 o, u64& v) { if (o / 8 >= w.size()) return false; v = w[o / 8]; return true; };
    ShaderHeader sh;
    const std::string err = ParseShaderHeader(h.w, sh);
    if (!err.empty()) std::printf("header: %s\n", err.c_str());
    return Translate(BuildCfg(read, 8, static_cast<u32>(w.size() * 8)), read, sh);
}
static void Spirv(const char* name, const ir::Program& p, SpirvStage stage, const StageInterface* iface = nullptr) {
    const SpirvResult r = EmitSpirv(p, stage, DenormMode::Preserve, iface);
    CHECK(r.error.empty(), "%s: %s", name, r.error.c_str());
    const std::string st = CheckSpirvStructure(r.words);
    CHECK(st.empty(), "%s structure: %s", name, st.c_str());
    if (const char* dir = std::getenv("NEXUS_SPIRV_OUT")) {
        const std::string path = std::string(dir) + "/" + name + ".spv";
        if (FILE* f = std::fopen(path.c_str(), "wb")) { std::fwrite(r.words.data(), 4, r.words.size(), f); std::fclose(f); }
    }
}
static bool Refused(const ir::Program& p, const char* what) {
    const bool ok = !p.Translated() && p.unsupported[0].what.find(what) != std::string::npos;
    if (!ok) std::printf("expected refusal '%s', got: %s\n", what, p.Translated() ? "(translated)" : p.unsupported[0].what.c_str());
    return ok;
}

int main() {
    { // vertex shader: position = attribute 0 scaled by cbuf0[4]; attribute 1 passed on; vertex id + 1 to output 2.x
        Asm a;
        a.Emit(Ald(0, 0x80, 4));          // r0..r3 = attribute 0
        a.Emit(Ldc(8, 0xFF, 0, 0x10));    // r8 = c0[0x10]
        for (u32 k = 0; k < 3; ++k) a.Emit(Fmul(k, k, 8));
        a.Emit(Ast(0, 0x70, 4));          // position
        a.Emit(Ald(4, 0x90, 4));          // r4..r7 = attribute 1
        a.Emit(Ast(4, 0x80, 4));          // output 0
        a.Emit(Ald(9, 0x2FC, 1));         // r9 = vertex id
        a.Mov32i(10, 1);
        a.Emit(Iadd(9, 9, 10));
        a.Emit(Ast(9, 0x90, 1));          // output 1.x
        a.Exit();
        ir::Program p = Build(a, VertexHeader(0x3, 0x3, true));
        CHECK(p.Translated(), "vertex shader: %s", p.Translated() ? "" : p.unsupported[0].what.c_str());
        ir::ThreadState s;
        s.input = [](u32 addr, u32 mode) -> u32 {
            if (mode != ir::InRaw) return 0xDEAD;
            if (addr >= 0x80 && addr < 0x90) return B(1.0f + (addr - 0x80) / 4);  // 1, 2, 3, 4
            if (addr >= 0x90 && addr < 0xA0) return 100 + (addr - 0x90) / 4;
            if (addr == 0x2FC) return 41;
            return 0;
        };
        s.cbuf = [](u32 i, u32 o) { return i == 0 && o == 0x10 ? B(0.5f) : 0u; };
        CHECK(ir::Run(p, s) == ir::RunResult::Exit, "vertex shader runs");
        CHECK(s.outputs[0x70] == B(0.5f) && s.outputs[0x74] == B(1.0f) && s.outputs[0x78] == B(1.5f) && s.outputs[0x7C] == B(4.0f), "position");
        CHECK(s.outputs[0x80] == 100 && s.outputs[0x8C] == 103 && s.outputs[0x90] == 42, "generic outputs and vertex id");
        Spirv("vertex_basic", p, SpirvStage::Vertex);
        ir::Program po = p;
        ir::Optimize(po, ir::LiveAtExit{});
        ir::ThreadState so = s;
        so.outputs.clear();
        CHECK(ir::Run(po, so) == ir::RunResult::Exit && so.outputs == s.outputs, "vertex shader optimised: same outputs");
        Spirv("vertex_basic_opt", po, SpirvStage::Vertex);
    }
    { // pixel shader: perspective input through the usual 1/w multiply, a flat input, a screen-linear
      // input, colour = (persp, flat bits + 1, linear * c1[8], FragCoord.x); KIL when flat == 7
        Asm b; // ISETP P0 = r1 == 8 (flat 7 + 1), then @P0 KIL
        b.Emit(Ipa(9, 0x7C, 0)); b.Emit(Rcp(9, 9)); b.Emit(Ipa(0, 0x80, 1, 9)); b.Emit(Ipa(1, 0x90, 0));
        b.Mov32i(10, 1); b.Emit(Iadd(1, 1, 10)); b.Emit(Ipa(2, 0xA0, 0)); b.Emit(Ldc(11, 0xFF, 1, 8)); b.Emit(Fmul(2, 2, 11));
        b.Emit(Ipa(3, 0x70, 0));
        b.Emit(Top(0x3660) | (u64{0} << 3) | 7 | (u64{1} << 8) | (u64{1} << 48) | (u64{2} << 49) | (u64{8} << 20) | (u64{7} << 39) | PT); // P0 = r1 == 8
        b.Kil(0);
        b.Exit();
        // slot 0 perspective (2), slot 1 constant (1), slot 2 screen-linear (3)
        ir::Program p = Build(b, PixelHeader(2 | (1 << 2) | (3 << 4), 0x1));
        CHECK(p.Translated(), "pixel shader: %s", p.Translated() ? "" : p.unsupported[0].what.c_str());
        CHECK(p.color_reg[0][0] == 0 && p.color_reg[0][3] == 3 && p.color_reg[1][0] == -1, "colour registers from the header");
        auto inputs = [](u32 flat) {
            return [flat](u32 addr, u32 mode) -> u32 {
                if ((mode & 0xF) == ir::InFragCoord) return addr == 0x7C ? B(0.25f) : addr == 0x70 ? B(10.5f) : 0u;
                if (addr == 0x80 && (mode & 0xF) == ir::InPerspective) return B(3.0f);
                if (addr == 0x90 && (mode & 0xF) == ir::InRaw) return flat;
                if (addr == 0xA0 && (mode & 0xF) == ir::InScreenLinear) return B(6.0f);
                return 0xBAD;
            };
        };
        ir::ThreadState s;
        s.input = inputs(5);
        s.cbuf = [](u32 i, u32 o) { return i == 1 && o == 8 ? B(0.5f) : 0u; };
        CHECK(ir::Run(p, s) == ir::RunResult::Exit, "pixel shader runs");
        // perspective: 3.0 * (1/w = 0.25) * (w = 4) = 3.0
        CHECK(s.r[0] == B(3.0f) && s.r[1] == 6 && s.r[2] == B(3.0f) && s.r[3] == B(10.5f), "colour %08x %08x %08x %08x", s.r[0], s.r[1], s.r[2], s.r[3]);
        ir::ThreadState k;
        k.input = inputs(7);
        k.cbuf = s.cbuf;
        CHECK(ir::Run(p, k) == ir::RunResult::Kill, "pixel shader kills");
        Spirv("fragment_basic", p, SpirvStage::Fragment);
        StageInterface alpha;
        alpha.alpha_func = 4; // greater
        alpha.alpha_ref = 0.5f;
        Spirv("fragment_alpha_test", p, SpirvStage::Fragment, &alpha);
        ir::Program po = p;
        ir::LiveAtExit live;
        for (u32 c = 0; c < 4; ++c) live.regs[c] = true;
        ir::Optimize(po, live);
        ir::ThreadState so;
        so.input = inputs(5);
        so.cbuf = s.cbuf;
        CHECK(ir::Run(po, so) == ir::RunResult::Exit && so.r[0] == s.r[0] && so.r[1] == s.r[1] && so.r[2] == s.r[2] && so.r[3] == s.r[3], "pixel shader optimised");
        Spirv("fragment_basic_opt", po, SpirvStage::Fragment);
    }
    { // LDC: 64-bit, index register, 8/16-bit forms, out of range
        Asm a;
        a.Mov32i(1, 4);
        a.Emit(Ldc(2, 1, 0, 0x8, 5));     // r2, r3 = c0[0xc], c0[0x10]
        a.Emit(Ldc(4, 0xFF, 0, 0x11, 0)); // u8 at 0x11
        a.Emit(Ldc(5, 0xFF, 0, 0x12, 3)); // s16 at 0x12
        a.Emit(Ldc(6, 1, 0, -8, 4));      // index 4 - 8 = -4: out of range, 0
        a.Exit();
        ir::Program p = Build(a, VertexHeader(0, 0, false));
        ir::ThreadState s;
        s.cbuf = [](u32 i, u32 o) { return i == 0 && o == 0xC ? 0x11111111u : i == 0 && o == 0x10 ? 0x80F1A2B3u : 0x55555555u; };
        CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit, "ldc runs");
        CHECK(s.r[2] == 0x11111111u && s.r[3] == 0x80F1A2B3u, "ldc 64-bit with index");
        CHECK(s.r[4] == 0xA2u && s.r[5] == 0xFFFF80F1u && s.r[6] == 0, "ldc u8 %08x, s16 %08x, out of range %08x", s.r[4], s.r[5], s.r[6]);
        Spirv("vertex_ldc", p, SpirvStage::Vertex);
    }
    // refusals
    // textures in the graphics stages: a pixel shader sampling with implicit level and with a bias
    // (fragment-only), writing the colour; a vertex shader sampling with an implicit level (level 0)
    {
        Asm a;
        a.Emit(Ipa(2, 0x80, 0)); a.Emit(Ipa(3, 0x84, 0));
        // TEXS 2D rgba: r0, r1 and r2, r3 (handle 0); TEX 2D .LB with bias in r8, mask 1 -> r4
        a.Emit((u64{0xd8} << 56) | (u64{1} << 53) | (u64{4} << 50) | (u64{2} << 28) | (u64{3} << 20) | (u64{2} << 8) | 0 | PT);
        a.Mov32i(8, B(1.0f));
        a.Emit((u64{0xc038} << 48) | (u64{2} << 55) | (u64{1} << 36) | (u64{1} << 31) | (u64{1} << 29) | (u64{8} << 20) | (u64{2} << 8) | 4 | PT);
        a.Exit();
        ir::Program p = Build(a, PixelHeader(1, 1));
        CHECK(p.Translated() && p.textures.size() == 2, "pixel textures translated");
        if (p.Translated()) Spirv("fragment_textures", p, SpirvStage::Fragment);
    }
    {
        Asm a;
        a.Emit(Ald(2, 0x80, 2));
        a.Emit((u64{0xd8} << 56) | (u64{1} << 53) | (u64{4} << 50) | (u64{0xFF} << 28) | (u64{3} << 20) | (u64{2} << 8) | 4 | PT);
        a.Emit(Ast(4, 0x70, 2)); a.Emit(Ast(4, 0x78, 2));
        a.Exit();
        ir::Program p = Build(a, VertexHeader(0x1, 0, true));
        CHECK(p.Translated() && !p.notes.empty() && p.notes[0].find("level 0") != std::string::npos, "vertex texture: implicit level noted as level 0");
        if (p.Translated()) Spirv("vertex_textures", p, SpirvStage::Vertex);
    }
    // derivatives: SHFL.BFLY (lane xor 1 or 2, quad bound) + FSWZADD 0x99 / 0xa5 -> fine d/dx, d/dy
    {
        auto shfl = [](u32 rd, u32 ra, u32 lane) { return (u64{0xef10} << 48) | (u64{7} << 48) | (u64{3} << 30) | (u64{3} << 28) | (u64{0x1c03} << 34) | (u64{lane} << 20) | (u64{ra} << 8) | rd | PT; };
        auto fswz = [](u32 rd, u32 ra, u32 rb, u32 op) { return (u64{0x50f8} << 48) | (u64{op} << 28) | (u64{rb} << 20) | (u64{ra} << 8) | rd | PT; };
        Asm a;
        a.Emit(Ipa(8, 0x80, 0));
        a.Emit(shfl(9, 8, 1)); a.Emit(fswz(0, 9, 8, 0x99));   // r0 = d/dx
        a.Emit(shfl(9, 8, 2)); a.Emit(fswz(1, 9, 8, 0xa5));   // r1 = d/dy
        a.Exit();
        ir::Program p = Build(a, PixelHeader(1, 1));
        CHECK(p.Translated(), "derivatives translated");
        if (p.Translated()) {
            int dx = 0, dy = 0;
            for (const auto& in : p.insts) if (in.op == ir::Opcode::FDeriv) (in.imm ? dy : dx)++;
            CHECK(dx == 1 && dy == 1, "one d/dx and one d/dy");
            Spirv("fragment_derivatives", p, SpirvStage::Fragment);
        }
        Asm b; b.Emit(Ipa(8, 0x80, 0)); b.Emit(shfl(9, 8, 1)); b.Emit(Fmul(0, 9, 8)); b.Exit();
        { const ir::Program p = Build(b, PixelHeader(1, 1)); CHECK(p.Translated() && EmitSpirv(p, SpirvStage::Fragment).error.empty(), "shfl read by fmul: the neighbour's value"); }
        Asm c; c.Emit(Ipa(8, 0x80, 0)); c.Emit(shfl(9, 8, 1)); c.Emit(fswz(0, 9, 8, 0xa5)); c.Exit();
        CHECK(Build(c, PixelHeader(1, 1)).Translated() && Build(c, PixelHeader(1, 1)).specials.count(0), "fswzadd d/dy op on a lane-1 shuffle: by lane");
        Asm d; d.Emit(Ipa(8, 0x80, 0)); d.Emit(shfl(9, 8, 1)); d.Mov32i(8, 0); d.Emit(fswz(0, 9, 8, 0x99)); d.Exit();
        CHECK(Build(d, PixelHeader(1, 1)).Translated() && Build(d, PixelHeader(1, 1)).specials.count(0), "source rewritten between shfl and fswzadd: by lane");
    }
    // front face (a[0x3FC]): all ones when front-facing
    {
        Asm a; a.Emit(Ipa(0, 0x3FC, 2)); a.Exit();
        ir::Program p = Build(a, PixelHeader(0, 1));
        CHECK(p.Translated(), "front face translated");
        if (p.Translated()) {
            for (bool front : {true, false}) {
                ir::ThreadState s;
                s.input = [front](u32 addr, u32) { return addr == 0x3FC ? (front ? 0xFFFFFFFFu : 0u) : 0u; };
                CHECK(ir::Run(p, s) == ir::RunResult::Exit && s.r[0] == (front ? 0xFFFFFFFFu : 0u), "front face value");
            }
            Spirv("fragment_front_face", p, SpirvStage::Fragment);
        }
    }
    // local memory (size from the header) and the Y direction in a pixel shader
    {
        Asm a;
        a.Emit(Ipa(8, 0x80, 0));
        a.Emit((u64{0xef50} << 48) | 8 | (u64{0xFF} << 8) | (u64{16} << 20) | (u64{4} << 48) | PT);   // STL [16] = r8
        a.Emit((u64{0xef40} << 48) | 0 | (u64{0xFF} << 8) | (u64{16} << 20) | (u64{4} << 48) | PT);   // LDL r0 = [16]
        a.Emit((u64{0xf0c8} << 48) | 1 | (u64{0x12} << 20) | PT);                                      // S2R r1 = Y direction
        a.Exit();
        Header h = PixelHeader(1, 1);
        h.Set(32, 24, 64); // local memory (low): 64 bytes
        ir::Program p = Build(a, h);
        CHECK(p.Translated() && p.local_bytes == 64 && p.specials.count(0x12), "pixel local memory and Y direction");
        if (p.Translated()) {
            ir::ThreadState s;
            s.input = [](u32 addr, u32) { return addr == 0x80 ? B(0.25f) : 0u; };
            s.special = [](u32 sr) { return sr == 0x12 ? B(-1.0f) : 0u; };
            CHECK(ir::Run(p, s) == ir::RunResult::Exit && s.r[0] == B(0.25f) && s.r[1] == B(-1.0f), "local round trip, Y direction");
            Spirv("fragment_local_ydir", p, SpirvStage::Fragment);
        }
    }
    // geometry shader (nouveau's pattern): handle 0 in r0; for each input vertex k: r1 = k,
    // ISBERD r1 = handle(r1), ALD position and generic 0.x of vertex r1, AST them (vertex register
    // r0), OUT.EMIT r0 = next handle; then OUT.CUT; a second invocation's id in r9 goes to 0x64 (layer)
    {
        auto ald_v = [](u32 rd, u32 addr, u32 words, u32 vreg) { return (u64{0xefd8} << 48) | rd | (u64{0xFF} << 8) | (u64{addr} << 20) | (u64{words - 1} << 47) | (u64{vreg} << 39) | PT; };
        auto ast_v = [](u32 rs, u32 addr, u32 words, u32 vreg) { return (u64{0xeff0} << 48) | rs | (u64{0xFF} << 8) | (u64{addr} << 20) | (u64{words - 1} << 47) | (u64{vreg} << 39) | PT; };
        auto isberd = [](u32 rd, u32 ra) { return (u64{0xefd0} << 48) | rd | (u64{ra} << 8) | PT; };
        auto out = [](u32 rd, u32 ra, u32 mode) { return (u64{0xf6e0} << 48) | rd | (u64{ra} << 8) | (u64{mode} << 39) | PT; }; // stream 0 (immediate)
        Asm a;
        a.Mov32i(0, 0);
        a.Emit((u64{0xf0c8} << 48) | 9 | (u64{0x11} << 20) | PT); // S2R r9 = invocation id
        for (u32 k = 0; k < 3; ++k) {
            a.Mov32i(1, k);
            a.Emit(isberd(1, 1));
            a.Emit(ald_v(4, 0x70, 4, 1));  // position
            a.Emit(ald_v(8, 0x80, 1, 1));  // generic 0.x
            a.Emit(ast_v(4, 0x70, 4, 0));
            a.Emit(ast_v(8, 0x80, 1, 0));
            a.Emit(ast_v(9, 0x64, 1, 0)); // layer
            a.Emit(out(0, 0, 1));          // emit
        }
        a.Emit(out(0, 0, 2));              // cut
        a.Exit();
        Header h = VertexHeader(0x1, 0x1, true);
        h.Set(10, 4, 4);          // geometry
        h.Set(120, 4, 7);         // triangle strip
        h.Set(128, 12, 3);        // three vertices
        h.Set(88, 8, 2);          // two invocations
        h.Set(424 + 4, 4, 0xF);   // (outputs: position)
        h.Set(192 + 16, 4, 0xF);  // inputs: position
        ir::Program p = Build(a, h);
        CHECK(p.Translated() && p.per_vertex_inputs, "geometry translated");
        if (p.Translated()) {
            ir::ThreadState s;
            s.vertex_input = [](u32 v, u32 addr) { return B(static_cast<float>(10 * v) + static_cast<float>(addr - 0x70) / 4.0f); };
            s.special = [](u32 sr) { return sr == 0x11 ? 1u : 0u; };
            CHECK(ir::Run(p, s) == ir::RunResult::Exit && s.emitted.size() == 3 && s.cuts == std::vector<size_t>{3}, "three vertices then a cut");
            if (s.emitted.size() == 3) {
                CHECK(s.emitted[1][0x70] == B(10.0f) && s.emitted[1][0x7C] == B(13.0f) && s.emitted[2][0x80] == B(20.0f + 4.0f), "per-vertex inputs to outputs");
                CHECK(s.emitted[0][0x64] == 1, "layer from the invocation id");
            }
            StageInterface gi;
            gi.geometry_input_vertices = 3;
            const SpirvResult r = EmitSpirv(p, SpirvStage::Geometry, DenormMode::Preserve, &gi);
            CHECK(r.error.empty() && CheckSpirvStructure(r.words).empty(), "geometry module: %s", r.error.c_str());
            if (const char* dir = std::getenv("NEXUS_SPIRV_OUT"))
                if (FILE* f = std::fopen((std::string(dir) + "/graphics_geometry.spv").c_str(), "wb")) { std::fwrite(r.words.data(), 4, r.words.size(), f); std::fclose(f); }
        }
        { // nouveau's handle computation: S2R invocation info, (info & 0xff) * (info >> 16 & 0xff) + k
            Asm g;
            g.Emit((u64{0xf0c8} << 48) | 2 | (u64{0x1d} << 20) | PT);                    // S2R r2 = invocation info
            g.Mov32i(4, 2);                                                              // vertex 2
            g.Emit((u64{0x5a00} << 48) | 5 | (u64{2} << 8) | (u64{2} << 20) | (u64{4} << 39) | PT); // IMAD r5 = r2 * r2 + r4
            g.Emit(isberd(5, 5));
            g.Emit(ald_v(8, 0x80, 1, 5));
            g.Emit(ast_v(8, 0x80, 1, 0));
            g.Emit(out(0, 0, 3));
            g.Exit();
            ir::Program pg = Build(g, h);
            ir::ThreadState s;
            s.vertex_input = [](u32 v, u32 addr) { return B(static_cast<float>(10 * v) + static_cast<float>(addr - 0x70) / 4.0f); };
            s.special = [](u32 sr) { return sr == 0x1D ? 3u << 16 : 0u; };
            CHECK(pg.Translated() && ir::Run(pg, s) == ir::RunResult::Exit && s.emitted.size() == 1 && s.emitted[0][0x80] == B(24.0f) && pg.specials.count(0x1D),
                  "invocation-info handle pattern reads vertex 2");
        }
        Asm b; b.Emit(out(0, 0, 1) | (u64{1} << 20)); b.Exit();
        CHECK(Refused(Build(b, h), "stream 1"), "geometry stream 1 refused");
        { // RZ as the vertex register: vertex 0 (compilers fold a zero index into RZ)
            Asm c; c.Emit(ald_v(4, 0x80, 1, 0xFF)); c.Emit(ast_v(4, 0x80, 1, 0)); c.Emit(out(0, 0, 1)); c.Exit();
            ir::Program pc = Build(c, h);
            ir::ThreadState s;
            s.vertex_input = [](u32 v, u32 addr) { return B(static_cast<float>(10 * v) + static_cast<float>(addr - 0x70) / 4.0f); };
            CHECK(pc.Translated() && ir::Run(pc, s) == ir::RunResult::Exit && s.emitted.size() == 1 && s.emitted[0][0x80] == B(4.0f), "RZ vertex register reads vertex 0");
        }
    }
    // tessellation (nouveau's code shape)
    {
        auto ald = [](u32 rd, u32 addr, u32 words, u32 vreg, bool patch, bool out) {
            return (u64{0xefd8} << 48) | rd | (u64{0xFF} << 8) | (u64{addr} << 20) | (u64{words - 1} << 47) | (u64{vreg} << 39) | (u64{patch} << 31) | (u64{out} << 32) | PT; };
        auto ast = [](u32 rs, u32 addr, u32 words, u32 vreg, bool patch) {
            return (u64{0xeff0} << 48) | rs | (u64{0xFF} << 8) | (u64{addr} << 20) | (u64{words - 1} << 47) | (u64{vreg} << 39) | (u64{patch} << 31) | PT; };
        auto isberd = [](u32 rd, u32 ra) { return (u64{0xefd0} << 48) | rd | (u64{ra} << 8) | PT; };
        const u64 bar_sync = (u64{0xf0a8} << 48) | (u64{0x80} << 32) | Bit(43) | Bit(44) | (u64{7} << 39) | PT;
        // control: copy input vertex [invocation] to output vertex [invocation], levels 2.0, patch attribute 0.x
        Asm a;
        a.Emit((u64{0xf0c8} << 48) | 0 | (u64{0x11} << 20) | PT); // S2R r0 = invocation id
        a.Emit(Top(0x5c98) | 1 | (u64{0} << 20) | (u64{0xF} << 39) | PT); // MOV r1 = r0
        a.Emit(isberd(1, 1));
        a.Emit(ald(4, 0x70, 4, 1, false, false));
        a.Emit(ast(4, 0x70, 4, 0, false));
        a.Emit(ald(8, 0x80, 1, 1, false, false));
        a.Emit(ast(8, 0x80, 1, 0, false));
        for (u32 r = 9; r < 13; ++r) a.Mov32i(r, B(2.0f));
        a.Emit(ast(9, 0x000, 4, 0xFF, true));   // outer levels
        a.Emit(ast(9, 0x010, 2, 0xFF, true));   // inner levels
        a.Emit(ast(8, 0x020, 1, 0xFF, true));   // patch attribute 0.x
        a.Emit(bar_sync);
        a.Mov32i(2, 0);
        a.Emit(ald(10, 0x80, 1, 2, false, true)); // output of vertex 0, read back
        a.Emit(ald(11, 0x000, 1, 0xFF, true, true)); // outer level 0, read back
        a.Exit();
        Header h = VertexHeader(0x1, 0x1, true);
        h.Set(10, 4, 2);    // tessellation control
        h.Set(88, 8, 3);    // three output vertices
        h.Set(192 + 16, 4, 0xF);
        ir::Program p = Build(a, h);
        CHECK(p.Translated() && p.per_vertex_outputs && p.per_vertex_inputs, "tessellation control translated");
        if (p.Translated()) {
            ir::ThreadState s;
            s.special = [](u32 sr) { return sr == 0x11 ? 1u : 0u; };
            s.vertex_input = [](u32 v, u32 addr) { return B(static_cast<float>(100 * v + addr)); };
            CHECK(ir::Run(p, s) == ir::RunResult::Exit, "control runs");
            CHECK(s.vertex_outputs[(u64{1} << 32) | 0x74] == B(100.0f + 0x74) && s.vertex_outputs[(u64{1} << 32) | 0x80] == B(100.0f + 0x80), "output vertex 1 = input vertex 1");
            CHECK(s.outputs[0x0 | ir::kPatchKey] == B(2.0f) && s.outputs[0x14 | ir::kPatchKey] == B(2.0f) && s.outputs[0x20 | ir::kPatchKey] == B(100.0f + 0x80), "patch outputs");
            CHECK(s.r[10] == 0 && s.r[11] == B(2.0f), "outputs read back (vertex 0 not written by this invocation)");
            const SpirvResult r = EmitSpirv(p, SpirvStage::TessControl);
            CHECK(r.error.empty() && CheckSpirvStructure(r.words).empty(), "control module: %s", r.error.c_str());
            if (const char* dir = std::getenv("NEXUS_SPIRV_OUT"))
                if (FILE* f = std::fopen((std::string(dir) + "/graphics_tess_control.spv").c_str(), "wb")) { std::fwrite(r.words.data(), 4, r.words.size(), f); std::fclose(f); }
        }
        { // a store that names no vertex (RZ) writes the thread's own
            Asm c;
            c.Mov32i(4, B(5.0f));
            c.Emit(ast(4, 0x80, 1, 0xFF, false));
            c.Emit(ald(5, 0x80, 1, 0xFF, false, true));
            c.Exit();
            ir::Program pc = Build(c, h);
            ir::ThreadState s;
            s.special = [](u32 sr) { return sr == 0x11 ? 2u : 0u; };
            CHECK(pc.Translated() && ir::Run(pc, s) == ir::RunResult::Exit && s.vertex_outputs.size() == 1 && s.vertex_outputs[(u64{2} << 32) | 0x80] == B(5.0f) && s.r[5] == B(5.0f),
                  "a control store without a vertex writes the thread's own");
        }
        // evaluation: tessellation coordinate (u, v) through the lane id, vertex 0's position, patch attribute 0.x
        Asm e;
        e.Emit((u64{0xf0c8} << 48) | 0 | (u64{0x00} << 20) | PT); // S2R r0 = lane id
        e.Emit(ald(1, 0x2F0, 1, 0, false, true));
        e.Emit(ald(2, 0x2F4, 1, 0, false, true));
        e.Mov32i(3, 0);
        e.Emit(isberd(3, 3));
        e.Emit(ald(4, 0x70, 4, 3, false, false));
        e.Emit(ald(8, 0x020, 1, 0xFF, true, false));
        e.Emit(ast(4, 0x70, 4, 0xFF, false));
        e.Emit(ast(1, 0x80, 2, 0xFF, false));
        e.Emit(ast(8, 0x88, 1, 0xFF, false));
        e.Exit();
        Header he = VertexHeader(0x1, 0x1, true);
        he.Set(10, 4, 3);   // tessellation evaluation
        he.Set(192 + 16, 4, 0xF);
        ir::Program pe = Build(e, he);
        CHECK(pe.Translated(), "tessellation evaluation translated");
        if (pe.Translated()) {
            ir::ThreadState s;
            s.input = [](u32 addr, u32) { return addr == 0x2F0 ? B(0.25f) : addr == 0x2F4 ? B(0.5f) : addr == (0x20 | ir::kPatchKey) ? B(7.0f) : 0u; };
            s.vertex_input = [](u32 v, u32 addr) { return B(static_cast<float>(100 * v + addr)); };
            CHECK(ir::Run(pe, s) == ir::RunResult::Exit && s.outputs[0x80] == B(0.25f) && s.outputs[0x84] == B(0.5f) && s.outputs[0x88] == B(7.0f) &&
                  s.outputs[0x70] == B(0x70), "evaluation: coordinate, patch input, vertex 0");
            StageInterface ti;
            ti.tess_domain = 1; ti.tess_spacing = 2; ti.tess_cw = true;
            const SpirvResult r = EmitSpirv(pe, SpirvStage::TessEval, DenormMode::Preserve, &ti);
            CHECK(r.error.empty() && CheckSpirvStructure(r.words).empty(), "evaluation module: %s", r.error.c_str());
            if (const char* dir = std::getenv("NEXUS_SPIRV_OUT"))
                if (FILE* f = std::fopen((std::string(dir) + "/graphics_tess_eval.spv").c_str(), "wb")) { std::fwrite(r.words.data(), 4, r.words.size(), f); std::fclose(f); }
        }
        Asm x; x.Emit((u64{0xf0c8} << 48) | 0 | PT); x.Emit(Iadd(1, 0, 0)); x.Exit();
        CHECK(Refused(Build(x, he), "lane id"), "lane id used as a value refused");
    }
    // depth output: the register after the sample mask's (4 x colour targets + 1), with or without a mask
    for (bool mask : {false, true}) {
        Asm a;
        a.Mov32i(5, B(0.5f));
        a.Exit();
        Header h = PixelHeader(0, 1);
        h.Set(609, 1, 1);
        if (mask) h.Set(608, 1, 1);
        const ir::Program p = Build(a, h);
        CHECK(p.Translated() && p.depth_reg == 5 && p.sample_mask_reg == (mask ? 4 : -1), "depth register (mask %d): %d", mask, p.depth_reg);
        if (p.Translated()) {
            ir::ThreadState s;
            CHECK(ir::Run(p, s) == ir::RunResult::Exit && s.r[5] == B(0.5f), "depth value");
            Spirv(mask ? "depth_mask" : "depth", p, SpirvStage::Fragment);
        }
    }
    { Asm a; a.Exit(); Header h = PixelHeader(0, 0); h.Set(576, 4, 0x3); h.Set(580, 4, 0xC); // red and green of target 0, blue and alpha of target 1: four registers each
      const ir::Program p = Build(a, h);
      CHECK(p.Translated() && p.color_reg[0][0] == 0 && p.color_reg[0][1] == 1 && p.color_reg[0][2] == -1 && p.color_reg[1][1] == -1 && p.color_reg[1][2] == 6 && p.color_reg[1][3] == 7, "partial component masks"); if (p.Translated()) Spirv("partial_colours", p, SpirvStage::Fragment); }
    { Asm a; a.Exit(); Header h = VertexHeader(0, 0, false); h.Set(10, 4, 4); h.Set(96 + 24, 4, 7); /* geometry, triangle strip, no vertex count */ CHECK(Refused(Build(a, h), "no output vertices"), "geometry stage without a vertex count"); }
    { Asm a; a.Exit(); Header h = VertexHeader(0, 0, false); h.Set(10, 4, 2); CHECK(Refused(Build(a, h), "no output vertices"), "tessellation control without output vertices"); }
    { // SC, as the state says: with perspective already in it, not divided by w
        Asm a; a.Emit(Ipa(0, 0x80, 3)); a.Exit();
        const ir::Program p = Build(a, PixelHeader(2, 1));
        ir::ThreadState s;
        s.input = [](u32 addr, u32) { return addr == 0x80 ? B(6.0f) : B(0.5f); };
        CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit && s.r[0] == B(6.0f), "ipa sc");
    }
    { // an attribute that the header does not declare: with perspective
        Asm a; a.Emit(Ipa(0, 0x80, 0)); a.Emit(Ipa(1, 0x60, 0)); a.Exit(); // and the primitive's number
        const ir::Program p = Build(a, PixelHeader(0, 1));
        ir::ThreadState s;
        s.input = [](u32 addr, u32) { return addr == 0x80 ? B(6.0f) : addr == 0x60 ? 41u : B(0.5f); };
        CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit && s.r[0] == B(3.0f) && s.r[1] == 41, "ipa undeclared, primitive id");
        if (p.Translated()) Spirv("pixel_primitive_id", p, SpirvStage::Fragment);
    }
    { // indexed attributes: r5 = AL2P(r4 + 0x90), then ALD.64 a[r5 + 8] and AST.64 a[r5 - 0x10]
        auto al2p = [](u32 rd, u32 ra, u32 off) { return Top(0xefa0) | rd | (u64{ra} << 8) | (u64{off & 0x7FF} << 20) | (u64{7} << 44) | PT; };
        auto at = [](u64 w, u32 ra) { return (w & ~(u64{0xFF} << 8)) | (u64{ra} << 8); };
        Asm a;
        a.Emit(al2p(5, 4, 0x90));
        a.Emit(at(Ald(0, 8, 2), 5));
        a.Emit(al2p(6, 4, 0x80));
        a.Emit(at(Ast(0, 4, 2), 6));
        a.Exit();
        const ir::Program p = Build(a, VertexHeader(0x7, 0x3, true));
        for (u32 index : {0u, 0x10u}) {
            ir::ThreadState s;
            s.r[4] = index;
            s.input = [](u32 addr, u32) { return addr * 0x100; };
            CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit && s.r[0] == (0x98 + index) * 0x100 && s.r[1] == (0x9C + index) * 0x100, "indexed ald: %x %x", s.r[0], s.r[1]);
            CHECK(s.outputs.size() == 2 && s.outputs[0x84 + index] == s.r[0] && s.outputs[0x88 + index] == s.r[1], "indexed ast");
        }
        Spirv("indexed_attributes", p, SpirvStage::Vertex);
    }
    { // IPA at an offset: attribute 0.x (perspective) and the position's w at (0.25, -0.5) of a pixel
        Asm a;
        a.Mov32i(8, 0xF8000400u);
        const u64 off = u64{2} << 52;
        auto with = [](u64 w, u32 r) { return (w & ~(u64{0xFF} << 39)) | (u64{r} << 39); };
        a.Emit(with(Ipa(0, 0x80, 0), 8) | off);
        a.Emit(with(Ipa(1, 0x7C, 0), 8) | off);
        a.Exit();
        const ir::Program p = Build(a, PixelHeader(2, 1));
        CHECK(p.Translated(), "ipa at an offset: %s", p.Translated() ? "" : p.unsupported[0].what.c_str());
        Spirv("ipa_offset", p, SpirvStage::Fragment);
    }
    { Asm a; a.Emit((Ast(0, 0x80, 1) & ~(u64{0xF} << 16)) | (u64{1} << 16)); a.Exit(); CHECK(Build(a, VertexHeader(0, 1, false)).Translated(), "predicated ast"); Spirv("vertex_predicated_output", Build(a, VertexHeader(0, 1, false)), SpirvStage::Vertex); }
    { Asm a; a.Emit(Ald(0, 0x80, 1)); a.Exit(); CHECK(Refused(Build(a, PixelHeader(2, 1)), "outside a vertex, geometry or tessellation shader"), "ald in a pixel shader"); }
    { Asm a; a.Kil(); CHECK(Refused(Build(a, VertexHeader(0, 0, false)), "KIL outside a pixel shader"), "kil in a vertex shader"); }
    { // layer and viewport index from a vertex shader; the layer left out when a register chooses it
        Asm a;
        a.Emit(Ast(0, 0x64, 1));
        a.Emit(Ast(1, 0x68, 1));
        a.Exit();
        const ir::Program p = Build(a, VertexHeader(0, 0, false));
        CHECK(p.Translated(), "layer output from a vertex shader");
        Spirv("vertex_layer_viewport", p, SpirvStage::Vertex);
        StageInterface no_layer;
        no_layer.ignore_layer = true;
        no_layer.point_size = 4.0f;
        Spirv("vertex_layer_ignored", p, SpirvStage::Vertex, &no_layer);
    }
    { // the point coordinate, and the layer and viewport index in a pixel shader
        Asm a;
        a.Emit(Ipa(0, 0x2E0, 0));
        a.Emit(Ipa(1, 0x2E4, 0));
        a.Emit(Ipa(2, 0x64, 2));
        a.Emit(Ipa(3, 0x68, 2));
        a.Exit();
        const ir::Program p = Build(a, PixelHeader(0, 1));
        CHECK(p.Translated(), "point coordinate and layer inputs: %s", p.Translated() ? "" : p.unsupported[0].what.c_str());
        StageInterface bottom;
        bottom.point_origin_bottom = true;
        Spirv("fragment_point_layer", p, SpirvStage::Fragment, &bottom);
    }
    std::printf("shader graphics: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
