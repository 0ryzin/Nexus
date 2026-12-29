// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader compiler, texture instructions (TEXS, TLDS, TLD4S, TEX, TLD, TLD4, TXQ): which
// registers each form reads as layer, coordinates, level and depth reference, where its results
// go, what the IR records about the operation, and SPIR-V for every form (structure checked here;
// written out with NEXUS_SPIRV_OUT for spirv-val in CI). The texture itself is a test model that
// records the request, so routing is checked exactly; sampling arithmetic is the GPU's (lavapipe
// in CI). NEXUS_DUMP_WORDS=1 prints the words for envydis.
#include <bit>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "gpu/shader/draw_value.h"
#include "gpu/shader/ir_interp.h"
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
static constexpr u64 PT = u64{7} << 16;
static constexpr u32 RZ = 0xFF;
static bool g_dump = std::getenv("NEXUS_DUMP_WORDS") != nullptr;

// Encodings (fields as envydis describes them; nouveau's GM107 emitter uses the same)
static u64 Texs(u32 mode, u32 sel, u32 rd, u32 ra, u32 rb, u32 rd2, u32 h, bool f32 = true) {
    return (u64{0xd0} << 56) | (u64{f32} << 59) | (u64{mode} << 53) | (u64{sel} << 50) | (u64{h} << 36) | (u64{rd2} << 28) | (u64{rb} << 20) | (u64{ra} << 8) | rd | PT;
}
static u64 Tlds(u32 mode, u32 sel, u32 rd, u32 ra, u32 rb, u32 rd2, u32 h) {
    return (u64{0xd2} << 56) | (u64{1} << 59) | (u64{mode} << 53) | (u64{sel} << 50) | (u64{h} << 36) | (u64{rd2} << 28) | (u64{rb} << 20) | (u64{ra} << 8) | rd | PT;
}
static u64 Tld4s(u32 comp, bool dc, u32 rd, u32 ra, u32 rb, u32 rd2, u32 h) {
    return (u64{0xdf} << 56) | (u64{comp} << 52) | (u64{dc} << 50) | (u64{h} << 36) | (u64{rd2} << 28) | (u64{rb} << 20) | (u64{ra} << 8) | rd | PT;
}
// dim: 0 1D, 1 2D, 2 3D, 3 cube
static u64 TexV(u32 lod, bool dc, u32 mask, u32 dim, bool array, u32 rd, u32 ra, u32 rb, u32 h) {
    return (u64{0xc038} << 48) | (u64{lod} << 55) | (u64{dc} << 50) | (u64{h} << 36) | (u64{mask} << 31) | (u64{dim} << 29) | (u64{array} << 28) | (u64{rb} << 20) | (u64{ra} << 8) | rd | PT;
}
static u64 Tld(bool ll, u32 mask, u32 dim, bool array, u32 rd, u32 ra, u32 rb, u32 h) {
    return (u64{0xdc38} << 48) | (u64{ll} << 55) | (u64{h} << 36) | (u64{mask} << 31) | (u64{dim} << 29) | (u64{array} << 28) | (u64{rb} << 20) | (u64{ra} << 8) | rd | PT;
}
static u64 Tld4(u32 comp, bool dc, u32 mask, u32 dim, bool array, u32 rd, u32 ra, u32 rb, u32 h) {
    return (u64{0xc838} << 48) | (u64{comp} << 56) | (u64{dc} << 50) | (u64{h} << 36) | (u64{mask} << 31) | (u64{dim} << 29) | (u64{array} << 28) | (u64{rb} << 20) | (u64{ra} << 8) | rd | PT;
}
static u64 Txq(u32 query, u32 mask, u32 rd, u32 ra, u32 h) {
    return (u64{0xdf48} << 48) | (u64{h} << 36) | (u64{mask} << 31) | (u64{query} << 22) | (u64{ra} << 8) | rd | PT;
}

constexpr u64 kSkipOne = ~u64{0}; // @p0 BRA over the next instruction
static ir::Program Build(const std::vector<u64>& insns) {
    Asm a;
    for (size_t k = 0; k < insns.size(); ++k) {
        const std::string over = "over" + std::to_string(k);
        if (insns[k] == kSkipOne) a.Bra(over, 0); else a.Emit(insns[k]);
        if (k && insns[k - 1] == kSkipOne) a.Label("over" + std::to_string(k - 1));
    }
    a.Exit();
    const auto w = a.Finish();
    if (g_dump) { for (u64 x : w) std::printf("0x%016llx ", static_cast<unsigned long long>(x)); std::printf("\n"); }
    auto read = [w](u32 o, u64& v) { if (o / 8 >= w.size()) return false; v = w[o / 8]; return true; };
    return Translate(BuildCfg(read, 8, static_cast<u32>(w.size() * 8)), read);
}

struct Request { ir::TexInfo info; std::vector<u32> args; };
// Runs the program with registers r[k] = 0x1000 + k (unless set) and a texture that records
// each request and returns 0xA0 + component (+ 0x10 per request).
static bool Run(const ir::Program& p, ir::ThreadState& s, std::vector<Request>& reqs) {
    s.texture = [&](const ir::TexInfo& t, const u32* args) {
        Request q{t, {}};
        u32 n = 0;
        for (const ir::Inst& in : p.insts) if (in.op == ir::Opcode::Tex && p.tex.data() + in.imm == &t) n = in.nargs;
        q.args.assign(args, args + n);
        reqs.push_back(q);
        const u32 base = 0xA0 + 0x10 * static_cast<u32>(reqs.size() - 1);
        return std::array<u32, 4>{base, base + 1, base + 2, base + 3};
    };
    return p.Translated() && ir::Run(p, s) == ir::RunResult::Exit;
}
static void Fill(ir::ThreadState& s) { for (u32 k = 0; k < 255; ++k) s.r[k] = 0x1000 + k; }

static int spirv_count;
static void Spirv(const char* name, const ir::Program& p, SpirvStage stage = SpirvStage::TestCompute) {
    const SpirvResult r = EmitSpirv(p, stage);
    CHECK(r.error.empty(), "%s: %s", name, r.error.c_str());
    const std::string st = CheckSpirvStructure(r.words);
    CHECK(st.empty(), "%s structure: %s", name, st.c_str());
    if (const char* dir = std::getenv("NEXUS_SPIRV_OUT")) {
        const std::string path = std::string(dir) + "/textures_" + name + ".spv";
        if (FILE* f = std::fopen(path.c_str(), "wb")) { std::fwrite(r.words.data(), 4, r.words.size(), f); std::fclose(f); }
    }
    ++spirv_count;
}
static bool Refused(const ir::Program& p, const char* what) {
    for (const auto& u : p.unsupported) if (u.what.find(what) != std::string::npos) return true;
    if (!p.unsupported.empty()) std::printf("  (refused for another reason: %s)\n", p.unsupported[0].what.c_str());
    return false;
}

int main() {
    using ir::TexDim; using ir::TexKind; using ir::TexLod;
    // ---- TEXS ----
    { // 2D, implicit level: x in ra, y in rb; rgba: r4, r5 and (second destination) r6, r7
        const ir::Program p = Build({Texs(1, 4, 4, 2, 3, 6, 9)});
        ir::ThreadState s; Fill(s); std::vector<Request> q;
        CHECK(Run(p, s, q) && q.size() == 1, "texs 2d runs");
        if (q.size() == 1) {
            CHECK(q[0].info.kind == TexKind::Sample && q[0].info.dim == TexDim::D2 && !q[0].info.array && q[0].info.lod == TexLod::Implicit && q[0].info.handle == 9, "texs 2d info");
            CHECK(q[0].args == (std::vector<u32>{0x1002, 0x1003}), "texs 2d coordinates from ra, rb");
        }
        CHECK(s.r[4] == 0xA0 && s.r[5] == 0xA1 && s.r[6] == 0xA2 && s.r[7] == 0xA3, "texs rgba destinations");
        CHECK(p.textures.size() == 1 && p.textures.count(9), "texs binding recorded");
        Spirv("texs_2d", p);
    }
    { // 2D explicit level: x, y in ra, ra+1; level in rb. rg -> r4, r5 (no second destination)
        const ir::Program p = Build({Texs(3, 4, 4, 2, 8, RZ, 1)});
        ir::ThreadState s; Fill(s); std::vector<Request> q;
        CHECK(Run(p, s, q) && q.size() == 1 && q[0].info.lod == TexLod::Explicit && q[0].info.lod_arg == 2 &&
              q[0].args == (std::vector<u32>{0x1002, 0x1003, 0x1008}), "texs 2d ll operands");
        CHECK(s.r[4] == 0xA0 && s.r[5] == 0xA1 && s.r[6] == 0x1006, "texs rg destinations, r6 untouched");
        Spirv("texs_2d_ll", p);
    }
    { // 2D array: layer, x in ra, ra+1; y in rb. Layer: low 16 bits
        ir::Program p = Build({Texs(7, 0, 4, 2, 8, RZ, 1)});
        ir::ThreadState s; Fill(s); s.r[2] = 0x70003; std::vector<Request> q;
        CHECK(Run(p, s, q) && q.size() == 1 && q[0].info.array && q[0].info.array_arg == 2 &&
              q[0].args == (std::vector<u32>{0x1003, 0x1008, 3}), "texs a2d: x, y, layer (low 16 bits)");
        CHECK(s.r[4] == 0xA0, "texs r destination");
        Spirv("texs_a2d", p);
    }
    { // cube, explicit level: x, y in ra pair; z, level in rb pair. ga selection
        const ir::Program p = Build({Texs(13, 6, 4, 2, 8, RZ, 1)});
        ir::ThreadState s; Fill(s); std::vector<Request> q;
        CHECK(Run(p, s, q) && q.size() == 1 && q[0].info.dim == TexDim::Cube && q[0].args == (std::vector<u32>{0x1002, 0x1003, 0x1008, 0x1009}), "texs cube ll operands");
        CHECK(s.r[4] == 0xA1 && s.r[5] == 0xA3, "texs ga destinations");
        Spirv("texs_cube_ll", p);
    }
    { // 2D depth compare: x, y in ra pair; reference in rb
        const ir::Program p = Build({Texs(4, 0, 4, 2, 8, RZ, 1)});
        ir::ThreadState s; Fill(s); std::vector<Request> q;
        CHECK(Run(p, s, q) && q.size() == 1 && q[0].info.shadow && q[0].info.dref_arg == 2 && q[0].args == (std::vector<u32>{0x1002, 0x1003, 0x1008}), "texs 2d dc operands");
        Spirv("texs_2d_dc", p);
    }
    { // 3D: x, y in ra pair, z in rb; 1D lz: x in ra; rba selection
        const ir::Program p = Build({Texs(10, 2, 4, 2, 8, 6, 1), Texs(0, 3, 10, 12, RZ, RZ, 2)});
        ir::ThreadState s; Fill(s); std::vector<Request> q;
        CHECK(Run(p, s, q) && q.size() == 2 && q[0].args == (std::vector<u32>{0x1002, 0x1003, 0x1008}) && q[1].info.dim == TexDim::D1 &&
              q[1].info.lod == TexLod::Zero && q[1].args == (std::vector<u32>{0x100c}), "texs 3d and 1d operands");
        CHECK(s.r[4] == 0xA0 && s.r[5] == 0xA2 && s.r[6] == 0xA3 && s.r[10] == 0xB3, "texs rba and a destinations");
        Spirv("texs_3d_1d", p);
    }
    { // a destination overlapping a source: all sources are read first
        const ir::Program p = Build({Texs(1, 4, 2, 2, 3, RZ, 1)});
        ir::ThreadState s; Fill(s); std::vector<Request> q;
        CHECK(Run(p, s, q) && q.size() == 1 && q[0].args == (std::vector<u32>{0x1002, 0x1003}) && s.r[2] == 0xA0 && s.r[3] == 0xA1, "texs in place");
    }
    // ---- TLDS ----
    { // 2D lz: x in ra, y in rb (integers); 2D ll: x, y in ra pair, level in rb; array: layer in ra, x, y in rb pair
        const ir::Program p = Build({Tlds(2, 0, 4, 2, 3, RZ, 1), Tlds(5, 4, 5, 2, 8, RZ, 1), Tlds(8, 4, 10, 2, 8, RZ, 3)});
        ir::ThreadState s; Fill(s); std::vector<Request> q;
        CHECK(Run(p, s, q) && q.size() == 3, "tlds runs");
        if (q.size() == 3) {
            CHECK(q[0].info.kind == TexKind::Fetch && q[0].info.lod == TexLod::Zero && q[0].args == (std::vector<u32>{0x1002, 0x1003}), "tlds 2d lz");
            CHECK(q[1].info.lod == TexLod::Explicit && q[1].args == (std::vector<u32>{0x1002, 0x1003, 0x1008}), "tlds 2d ll");
            CHECK(q[2].info.array && q[2].args == (std::vector<u32>{0x1008, 0x1009, 0x1002}), "tlds a2d: x, y from rb pair, layer from ra");
        }
        CHECK(s.r[4] == 0xA0 && s.r[5] == 0xB0 && s.r[6] == 0xB1 && s.r[10] == 0xC0 && s.r[11] == 0xC1, "tlds destinations");
        Spirv("tlds", p);
    }
    // ---- TLD4S ----
    { // gather component 2: x in ra, y in rb; four results to r4, r5, r6, r7
        const ir::Program p = Build({Tld4s(2, false, 4, 2, 3, 6, 1), Tld4s(0, true, 10, 2, 8, RZ, 2)});
        ir::ThreadState s; Fill(s); std::vector<Request> q;
        CHECK(Run(p, s, q) && q.size() == 2 && q[0].info.kind == TexKind::Gather && q[0].info.gather_comp == 2 && q[0].args == (std::vector<u32>{0x1002, 0x1003}),
              "tld4s operands");
        if (q.size() == 2) CHECK(q[1].info.shadow && q[1].args == (std::vector<u32>{0x1002, 0x1003, 0x1008}), "tld4s dc operands");
        CHECK(s.r[4] == 0xA0 && s.r[5] == 0xA1 && s.r[6] == 0xA2 && s.r[7] == 0xA3 && s.r[10] == 0xB0 && s.r[11] == 0xB1 && s.r[12] == 0x100c,
              "tld4s destinations (no second destination: two)");
        Spirv("tld4s", p);
    }
    // ---- TEX ----
    { // 2D array, explicit level: layer, x, y in ra..ra+2; level in rb. Mask 1011: r4, r5, r6 = c0, c1, c3
        const ir::Program p = Build({TexV(3, false, 0xB, 1, true, 4, 2, 8, 7)});
        ir::ThreadState s; Fill(s); std::vector<Request> q;
        CHECK(Run(p, s, q) && q.size() == 1 && q[0].info.array && q[0].info.lod == TexLod::Explicit &&
              q[0].args == (std::vector<u32>{0x1003, 0x1004, 0x1002, 0x1008}), "tex a2d ll operands: x, y, layer, level");
        CHECK(s.r[4] == 0xA0 && s.r[5] == 0xA1 && s.r[6] == 0xA3 && s.r[7] == 0x1007, "tex masked destinations packed");
        Spirv("tex_a2d_ll", p);
    }
    { // cube, depth compare: x, y, z in ra..ra+2; reference in rb. Level zero 3D: x, y, z
        const ir::Program p = Build({TexV(0, true, 1, 3, false, 20, 2, 8, 1), TexV(1, false, 0xF, 2, false, 10, 2, RZ, 2)});
        ir::ThreadState s; Fill(s); std::vector<Request> q;
        CHECK(Run(p, s, q) && q.size() == 2 && q[0].info.shadow && q[0].info.dim == TexDim::Cube && q[0].args == (std::vector<u32>{0x1002, 0x1003, 0x1004, 0x1008}),
              "tex cube dc operands");
        if (q.size() == 2) CHECK(q[1].info.lod == TexLod::Zero && q[1].args == (std::vector<u32>{0x1002, 0x1003, 0x1004}), "tex 3d lz operands (lod %d, %zu args, %x)", static_cast<int>(q[1].info.lod), q[1].args.size(), q[1].args.empty() ? 0 : q[1].args[0]);
        CHECK(s.r[20] == 0xA0 && s.r[10] == 0xB0 && s.r[13] == 0xB3, "tex destinations");
        Spirv("tex_cube_dc_3d", p);
    }
    // ---- TLD, TLD4 ----
    { // TLD 3D explicit level: x, y, z in ra..; level in rb. TLD4 2D component 1
        const ir::Program p = Build({Tld(true, 0xF, 2, false, 4, 2, 8, 1), Tld4(1, false, 0xF, 1, false, 10, 2, RZ, 2)});
        ir::ThreadState s; Fill(s); std::vector<Request> q;
        CHECK(Run(p, s, q) && q.size() == 2 && q[0].info.kind == TexKind::Fetch && q[0].args == (std::vector<u32>{0x1002, 0x1003, 0x1004, 0x1008}), "tld operands");
        if (q.size() == 2) CHECK(q[1].info.kind == TexKind::Gather && q[1].info.gather_comp == 1 && q[1].args == (std::vector<u32>{0x1002, 0x1003}), "tld4 operands");
        CHECK(s.r[7] == 0xA3 && s.r[10] == 0xB0, "tld, tld4 destinations");
        Spirv("tld_tld4", p);
    }
    // ---- TXQ ----
    { // size of a sampled 2D texture: width, height and levels (mask 1011) at the level in ra
        const ir::Program p = Build({Texs(1, 0, 20, 2, 3, RZ, 5), Txq(1, 0xB, 4, 9, 5)});
        ir::ThreadState s; Fill(s); std::vector<Request> q;
        CHECK(Run(p, s, q) && q.size() == 2 && q[1].info.kind == TexKind::QuerySize && q[1].info.dim == TexDim::D2 && q[1].args == (std::vector<u32>{0x1009}),
              "txq operands and kind from the sampling");
        CHECK(s.r[4] == 0xB0 && s.r[5] == 0xB1 && s.r[6] == 0xB3, "txq destinations");
        Spirv("txq", p);
        CHECK(Refused(Build({Texs(1, 0, 20, 2, 3, RZ, 5), Txq(1, 0xF, 4, 9, 5)}), "size component 2"), "txq depth of a 2D texture refused");
        const ir::Program alone = Build({Txq(1, 0x3, 4, 9, 5)});
        CHECK(alone.Translated() && alone.images.size() == 1 && alone.images[0].query && alone.images[0].handle == 5 && alone.textures.empty(), "txq of a texture the program does not sample: a record");
        Spirv("txq_alone", alone);
        CHECK(Refused(Build({Texs(1, 0, 20, 2, 3, RZ, 5), Txq(2, 0x1, 4, 9, 5)}), "only the dimensions"), "txq texture type refused");
    }
    // ---- refusals ----
    { // TEXS.F16: rgba as halves, two to a register; one component alone in the low half
        const ir::Program p = Build({Texs(1, 4, 4, 2, 3, 6, 1, false), Texs(1, 0, 10, 2, 3, RZ, 1, false)});
        ir::ThreadState s; Fill(s);
        s.texture = [](const ir::TexInfo&, const u32*) { return std::array<u32, 4>{B(1.0f), B(-2.0f), B(0.5f), 0}; };
        CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit && s.r[4] == 0xC0003C00u && s.r[6] == 0x3800u && s.r[5] == 0x1005 && s.r[7] == 0x1007 && s.r[10] == 0x3C00u,
              "texs f16: %x %x %x", s.r[4], s.r[6], s.r[10]);
        Spirv("texs_f16", p);
        StageInterface in;
        in.texture_kind[1] = AttrType::Uint;
        CHECK(EmitSpirv(p, SpirvStage::TestCompute, DenormMode::Preserve, &in).error.find("half-precision") != std::string::npos, "texs f16 of an integer texture refused");
    }
    { // the .B forms: r8 holds the handle, read from c[3][0x24]. TEX.B 2D LL: rb = handle, level; TLD.B 2D
      // LL; TLD4.B component 2 with an offset; TXQ.B: ra = handle, level; TXD.B: ra = handle, coordinates
        const u64 ldc = 0xef94000000000000ull | PT | 8 | (u64{255} << 8) | (u64{0x24} << 20) | (u64{3} << 36);
        auto v = [](u32 top, u32 mask, u32 rd, u32 ra, u32 rb) { return (u64{top} << 48) | (u64{mask} << 31) | (u64{1} << 29) | (u64{rb} << 20) | (u64{ra} << 8) | rd | PT; };
        const u64 mov_off = 0x010000000000f000ull | (u64{0x0102} << 20) | 9 | PT;
        const ir::Program p = Build({ldc, v(0xdeb8, 0xF, 20, 2, 8) | (u64{3} << 37), v(0xddb8, 0xF, 24, 2, 8), mov_off,
                                     v(0xdef8, 0xF, 28, 2, 8) | (u64{2} << 38) | (u64{1} << 36), v(0xdf50, 0x3, 32, 8, 0) | (u64{1} << 22), v(0xde78, 0xF, 36, 8, 12)});
        ir::ThreadState s; Fill(s); std::vector<Request> q;
        s.cbuf = [](u32 slot, u32 off) { return slot == 3 && off == 0x24 ? 0x1008u : 0u; };
        CHECK(Run(p, s, q) && q.size() == 5, "bindless forms: %s", p.Translated() ? "" : p.unsupported[0].what.c_str());
        if (q.size() == 5) {
            for (const Request& r : q) CHECK(r.info.handle == ir::CbufHandle(3, 0x24), "bindless: the handle's place (%x)", r.info.handle);
            CHECK(q[0].info.lod == TexLod::Explicit && q[0].args == (std::vector<u32>{0x1002, 0x1003, 0x1009}), "tex.b operands");
            CHECK(q[1].info.kind == TexKind::Fetch && q[1].args == (std::vector<u32>{0x1002, 0x1003, 0x1009}), "tld.b operands");
            CHECK(q[2].info.gather_comp == 2 && q[2].info.offset_const && q[2].info.offset_value == 0x0102, "tld4.b operands");
            CHECK(q[3].info.kind == TexKind::QuerySize && q[3].args == (std::vector<u32>{0x0102}), "txq.b operands");
            CHECK(q[4].info.lod == TexLod::Grad && q[4].args == (std::vector<u32>{0x0102, 0x100a, 0x100c, 0x100d, 0x100e, 0x100f}), "txd.b operands");
        }
        CHECK(p.textures.size() == 1, "bindless: one texture");
        { // The handle out of a table in memory, at an index made of a constant buffer word that may be past the table's end:
          // the same for the whole draw, so it can be worked out before it (as programs of Switch 2 games have it)
            const auto word = [](u32 rd, u32 slot, u32 at) { return 0xef94000000000000ull | PT | rd | (u64{255} << 8) | (u64{at} << 20) | (u64{slot} << 36); };
            const u64 low20 = 0x0400000000000000ull | PT | 10 | (u64{10} << 8) | (u64{0xFFFFF} << 20);
            const u64 below = 0x5b60000000000000ull | PT | 7 | (u64{1} << 3) | (u64{10} << 8) | (u64{14} << 20) | (u64{7} << 39) | (u64{1} << 49); // ISETP.LT.U32 p1 = r10 < r14
            const u64 or0 = 0x5ca0000000000000ull | PT | 10 | (u64{10} << 8) | (u64{255} << 20) | (u64{1} << 39);                                // SEL r10 = p1 ? r10 : 0
            const u64 times32 = 0x3848000000000000ull | PT | 10 | (u64{10} << 8) | (u64{5} << 20);
            const u64 add = 0x5c10000000000000ull | PT | 10 | (u64{10} << 8) | (u64{12} << 20) | (u64{1} << 47), carry = 0x5c10000000000000ull | PT | 11 | (u64{255} << 8) | (u64{13} << 20) | (u64{1} << 43);
            const u64 load = 0xeed0000000000000ull | PT | 8 | (u64{10} << 8) | (u64{0x10} << 20) | (u64{1} << 45) | (u64{4} << 48);
            const u64 nothing = 0x5c98078000000000ull | PT | 40 | (u64{40} << 20);
            const u64 tex = v(0xdeb8, 0xF, 20, 2, 8) | (u64{3} << 37);
            for (const bool blocks : {false, true}) {
                std::vector<u64> code = {word(10, 4, 0x88), low20, word(14, 5, 0x2ec), below, or0, times32, word(12, 0, 0x520), word(13, 0, 0x524), add, carry};
                if (blocks) { code.push_back(kSkipOne); code.push_back(nothing); }
                code.push_back(load); code.push_back(tex);
                const ir::Program t = Build(code);
                CHECK(t.Translated() && t.handle_exprs.size() == 1 && !t.handle_exprs[0].steps.empty() && t.blocks.size() >= (blocks ? 3u : 1u), "a handle out of a table: %zu blocks, %s", t.blocks.size(), t.Translated() ? "" : t.unsupported[0].what.c_str());
                if (!t.Translated() || t.handle_exprs.empty()) continue;
                CHECK(ValidSteps(t.handle_exprs[0].steps), "a handle out of a table: steps in order");
                for (const u32 index : {3u, 9u}) { // 8 elements
                    const auto cbuf = [&](u32 slot, u32 off, u32& w) { w = slot == 4 && off == 0x88 ? 0xABC00000u | index : slot == 5 && off == 0x2ec ? 8u : slot == 0 && off == 0x520 ? 0xFFFFFFF0u : slot == 0 && off == 0x524 ? 0x5u : 0u; return true; };
                    u64 asked = 0;
                    u32 got = 0;
                    const bool ok = DrawValue(t.handle_exprs[0].steps, cbuf, [&](u64 at, u32& w) { asked = at; w = 0x12300456; return true; }, got);
                    CHECK(ok && got == 0x12300456 && asked == 0x5FFFFFFF0ull + (index < 8 ? index * 32 : 0) + 0x10, "a handle out of a table: read at %llx", static_cast<unsigned long long>(asked));
                    CHECK(!DrawValue(t.handle_exprs[0].steps, cbuf, [](u64, u32&) { return false; }, got), "a table that is not mapped");
                }
                Spirv(blocks ? "bindless_table_blocks" : "bindless_table", t);
            }
            // The index from what differs between pixels: not one value
            CHECK(Refused(Build({times32, word(12, 0, 0x520), word(13, 0, 0x524), add, carry, load, tex}), "not made of constant buffer words"), "a table indexed by a register from nowhere");
        }
        Spirv("bindless", p);
        { // a handle that is a sum: worked out before the draw
            const ir::Program sum = Build({ldc, 0x5c18000000000000ull | PT | 8 | (u64{8} << 8) | (u64{8} << 20), v(0xdeb8, 0xF, 20, 2, 8)});
            CHECK(sum.Translated() && sum.handle_exprs.size() == 1 && !sum.handle_exprs[0].steps.empty(), "a computed handle");
        }
        // A texture's word and a sampler's kept apart: tex & 0xFFFFF | sampler << 20, by TEX.B, and TXQ.B
        const u64 ldc2 = 0xef94000000000000ull | PT | 9 | (u64{255} << 8) | (u64{0x30} << 20) | (u64{4} << 36);
        const u64 mask = 0x0400000000000000ull | PT | 8 | (u64{8} << 8) | (u64{0xFFFFF} << 20); // LOP32I.AND
        const u64 shl = 0x3848000000000000ull | PT | 9 | (u64{9} << 8) | (u64{20} << 20);
        const u64 lor2 = 0x5c40000000000000ull | (u64{1} << 41) | PT | 8 | (u64{8} << 8) | (u64{9} << 20); // LOP.OR
        const ir::Program two = Build({ldc, ldc2, mask, shl, lor2, v(0xdeb8, 0xF, 20, 2, 8) | (u64{3} << 37), v(0xdf50, 0x3, 32, 8, 0) | (u64{1} << 22)});
        CHECK(two.Translated(), "two words: %s", two.Translated() ? "" : two.unsupported[0].what.c_str());
        CHECK(two.handle_exprs.size() == 1 && two.textures.size() == 1 && two.textures.begin()->first == ir::kHandleExpr, "two words: one handle, one texture (%zu, %zu)", two.handle_exprs.size(), two.textures.size());
        if (!two.handle_exprs.empty()) {
            const ir::HandleExpr& x = two.handle_exprs[0];
            CHECK(x.terms.size() == 2 && !x.constant && x.terms[0] == (ir::HandleExpr::Term{3, 0x24, 0xFFFFF, 0}) && x.terms[1] == (ir::HandleExpr::Term{4, 0x30, 0xFFF, 20}), "two words: the terms");
        }
        Spirv("bindless_two", two);
        { // the same, plus zero (how a compiler writes a copy), and plus a bit field's worth of constant
            const auto plus = [](u32 k) { return 0x1c00000000000000ull | PT | 8 | (u64{8} << 8) | (u64{k} << 20); }; // IADD32I
            const ir::Program zero = Build({ldc, ldc2, mask, shl, lor2, plus(0), v(0xdeb8, 0xF, 20, 2, 8) | (u64{3} << 37)});
            CHECK(zero.Translated() && zero.handle_exprs == two.handle_exprs, "two words plus zero: %s", zero.Translated() ? "" : zero.unsupported[0].what.c_str());
            const ir::Program some = Build({ldc, mask, plus(7u << 20), v(0xdeb8, 0xF, 20, 2, 8) | (u64{3} << 37)});
            CHECK(some.Translated() && some.handle_exprs.size() == 1 && some.handle_exprs[0].constant == 7u << 20, "a word plus a constant above it");
            const ir::Program carry = Build({ldc, mask, plus(1), v(0xdeb8, 0xF, 20, 2, 8) | (u64{3} << 37)});
            u32 got = 0;
            CHECK(carry.Translated() && carry.handle_exprs.size() == 1 && DrawValue(carry.handle_exprs[0].steps, [](u32, u32, u32& w) { w = 0xFFF000FF; return true; }, [](u64, u32&) { return false; }, got) && got == 0x100, "a word plus a constant that can carry: a sum (%x)", got);
        }
        // The two put together by a bit field (BFI), a scaled sum (ISCADD) and a table (LOP3: (a & b) | c)
        for (u32 way = 0; way < 3; ++way) {
            const u64 bfi = 0x36f0000000000000ull | PT | 8 | (u64{9} << 8) | (u64{20 | 12 << 8} << 20) | (u64{8} << 39);
            const u64 iscadd = 0x5c18000000000000ull | PT | 8 | (u64{9} << 8) | (u64{8} << 20) | (u64{20} << 39);
            const u64 lop3 = 0x3c00000000000000ull | (u64{0xEA} << 48) | PT | 8 | (u64{8} << 8) | (u64{0xFFFFF} << 20 & (u64{0x7FFFF} << 20)) | (u64{9} << 39);
            const ir::Program p2 = way == 0 ? Build({ldc, ldc2, bfi, v(0xdeb8, 0xF, 20, 2, 8) | (u64{3} << 37)})
                                 : way == 1 ? Build({ldc, ldc2, iscadd, v(0xdeb8, 0xF, 20, 2, 8) | (u64{3} << 37)})
                                            : Build({ldc, ldc2, shl, lop3, v(0xdeb8, 0xF, 20, 2, 8) | (u64{3} << 37)});
            CHECK(p2.Translated() && p2.handle_exprs.size() == 1 && p2.handle_exprs[0].terms.size() == 2, "two words, way %u: %s", way, p2.Translated() ? "" : p2.unsupported[0].what.c_str());
        }
        // One of two words, by a predicate (SEL); and two arrays by one index (a table of textures, one of samplers), 24 bytes an element (XMAD)
        const u64 sel = 0x5ca0000000000000ull | PT | 8 | (u64{8} << 8) | (u64{9} << 20) | (u64{1} << 39);
        const ir::Program either = Build({ldc, ldc2, sel, v(0xdeb8, 0xF, 20, 2, 8) | (u64{3} << 37)});
        CHECK(either.Translated() && either.textures.size() == 2, "one of two handles: %zu %s", either.textures.size(), either.Translated() ? "" : either.unsupported[0].what.c_str());
        if (either.Translated())
            for (const bool first : {true, false}) {
                ir::ThreadState st; Fill(st); std::vector<Request> rq;
                st.p[1] = first;
                st.cbuf = [](u32 slot, u32) { return slot == 3 ? 0x700u : 0x900u; };
                CHECK(Run(either, st, rq) && rq.size() == 1 && either.handle_exprs[rq[0].info.handle & 0xFF].terms[0].slot == (first ? 3u : 4u), "one of two handles: the right one");
            }
        Spirv("bindless_either", either);
        {
            const u64 times24 = 0x3600000000000000ull | PT | 10 | (u64{4} << 8) | (u64{24} << 20) | (u64{255} << 39); // XMAD r10 = r4.low * 24
            const u64 t = 0xef94000000000000ull | PT | 8 | (u64{10} << 8) | (u64{0x40} << 20) | (u64{3} << 36), u = 0xef94000000000000ull | PT | 9 | (u64{10} << 8) | (u64{0x44} << 20) | (u64{3} << 36);
            const ir::Program both = Build({times24, t, u, shl, lor2, v(0xdeb8, 0xF, 20, 2, 8) | (u64{3} << 37)});
            CHECK(both.Translated() && both.textures.size() == 32, "two arrays by one index: %zu %s", both.textures.size(), both.Translated() ? "" : both.unsupported[0].what.c_str());
            if (both.Translated()) {
                CHECK(both.handle_exprs[2].terms.size() == 2 && both.handle_exprs[2].terms[0].offset == 0x70 && both.handle_exprs[2].terms[1].offset == 0x74, "two arrays: the third elements");
                ir::ThreadState st; Fill(st); std::vector<Request> rq;
                st.r[4] = 3;
                st.cbuf = [](u32, u32 off) { return off & 4 ? off >> 3 : off; };
                CHECK(Run(both, st, rq) && rq.size() == 1 && rq[0].info.handle == (ir::kHandleExpr | 3), "two arrays: the element read (%zu, %x)", rq.size(), rq.empty() ? 0 : rq[0].info.handle);
            }
        }
        CHECK(Refused(Build({ldc, shl, lor2, v(0xdeb8, 0xF, 20, 2, 8)}), "not made of constant buffer words"), "an unknown word in a handle refused");
        // An array: c[3][0x20 + 8 r4], the index not bounded, then masked to 0..3
        const u64 shl3 = 0x3848000000000000ull | PT | 10 | (u64{4} << 8) | (u64{3} << 20), low = 0x0400000000000000ull | PT | 4 | (u64{4} << 8) | (u64{3} << 20);
        const u64 at = 0xef94000000000000ull | PT | 8 | (u64{10} << 8) | (u64{0x20} << 20) | (u64{3} << 36);
        for (const bool masked : {false, true}) {
            const u64 nop = 0x50b0000000070f00ull;
            const ir::Program arr = Build({masked ? low : nop, shl3, at, v(0xdeb8, 0xF, 20, 2, 8) | (u64{3} << 37)});
            CHECK(arr.Translated() && arr.textures.size() == (masked ? 4u : 32u) && arr.array_handles.size() == arr.textures.size(), "an array: %zu elements %s", arr.textures.size(), arr.Translated() ? "" : arr.unsupported[0].what.c_str());
            if (!arr.Translated()) continue;
            CHECK(arr.handle_exprs[2].terms[0].offset == 0x30, "an array: where its third element is");
            ir::ThreadState st; Fill(st); std::vector<Request> rq;
            st.r[4] = 2;
            st.cbuf = [](u32 slot, u32 off) { return slot == 3 ? 0x700u + off : 0u; };
            CHECK(Run(arr, st, rq) && rq.size() == 1 && rq[0].info.handle == (ir::kHandleExpr | 2), "an array: the element read");
            Spirv(masked ? "bindless_array4" : "bindless_array", arr);
        }
    }
    { // TMML.LOD in a pixel program: 8.8 fixed point, the computed level then the one read
        ShaderHeader h{};
        h.shader_type = ShaderType::Pixel;
        Asm a;
        a.Emit(0xdf58000000000000ull | PT | (u64{5} << 36) | (u64{3} << 31) | (u64{1} << 29) | (u64{2} << 8) | 4);
        a.Exit();
        const auto w = a.Finish();
        auto read = [w](u32 o, u64& v) { if (o / 8 >= w.size()) return false; v = w[o / 8]; return true; };
        const ir::Program p = Translate(BuildCfg(read, 8, static_cast<u32>(w.size() * 8)), read, h);
        ir::ThreadState s; Fill(s);
        s.texture = [](const ir::TexInfo&, const u32*) { return std::array<u32, 4>{B(0.0f), B(-1.5f), 0, 0}; };
        CHECK(p.Translated() && ir::Run(p, s) == ir::RunResult::Exit && s.r[4] == static_cast<u32>(-384) && s.r[5] == 0, "tmml: %x %x %s", s.r[4], s.r[5], p.Translated() ? "" : p.unsupported[0].what.c_str());
        Spirv("tmml", p, SpirvStage::Fragment);
    }
    { // offsets: TEX 2D explicit level + offset (rb: level, offset; the offset a constant set just
      // before: Vulkan's ConstOffset), TLDS 2D LZ AOFFI ((x, y), offset; a register offset is added
      // to the coordinates), TLD4S AOFFI + DC ((x, y), (offset, reference)), TLD4 single offset
        const u64 mov_off = 0x010000000000f000ull | (u64{0x21} << 20) | 9 | PT; // MOV32I r9 = 0x21 (x 1, y 2)
        const ir::Program p = Build({mov_off, TexV(3, false, 1, 1, false, 20, 2, 8, 1) | (u64{1} << 54), Tlds(4, 0, 21, 2, 8, RZ, 2),
                                     Tld4s(0, true, 22, 2, 8, RZ, 3) | (u64{1} << 51), Tld4(0, false, 1, 1, false, 24, 2, 8, 4) | (u64{1} << 54)});
        ir::ThreadState s; Fill(s); std::vector<Request> q;
        CHECK(Run(p, s, q) && q.size() == 4, "offset forms translate");
        if (q.size() == 4) {
            CHECK(q[0].info.offset_const && q[0].info.offset_value == 0x21 && q[0].info.offset_arg == -1 &&
                  q[0].args == (std::vector<u32>{0x1002, 0x1003, 0x1008}), "tex: level, then the constant offset");
            CHECK(q[1].info.offset_arg == 2 && q[1].args == (std::vector<u32>{0x1002, 0x1003, 0x1008}), "tlds: register offset in rb");
            CHECK(q[2].info.offset_arg == 3 && q[2].info.dref_arg == 2 && q[2].args == (std::vector<u32>{0x1002, 0x1003, 0x21, 0x1008}),
                  "tld4s: offset (rb) then reference (rb + 1)");
            CHECK(q[3].info.offset_arg == 2 && q[3].args == (std::vector<u32>{0x1002, 0x1003, 0x1008}), "tld4: register offset in rb");
        }
        Spirv("offsets", p);
        for (u32 mode : {0u, 1u, 3u}) { // implicit, level zero, explicit (a bias needs a pixel program)
            const ir::Program v = Build({TexV(mode, false, 1, 1, false, 20, 2, 8, 1) | (u64{1} << 54)});
            CHECK(v.unsupported.empty() && !v.tex.empty() && v.tex[0].offset_arg >= 0 && !v.tex[0].offset_const, "sampling with a register offset (mode %u)", mode);
            Spirv("register offset", v);
        }
        { // TLD4.PTP: offsets (1, 2), (3, 4), (5, 6), (-1, 7) in r8, r9: four gathers, the last component of each
            const ir::Program g = Build({Tld4(0, false, 0xF, 1, false, 24, 2, 8, 4) | (u64{1} << 55)});
            ir::ThreadState t; Fill(t); t.r[8] = 0x04030201; t.r[9] = 0x07FF0605; std::vector<Request> r;
            CHECK(Run(g, t, r) && r.size() == 4, "tld4 ptp");
            if (r.size() == 4) CHECK((r[0].args[2] & 0xFFFF) == 0x0201 && (r[1].args[2] & 0xFFFF) == 0x0403 && (r[2].args[2] & 0xFFFF) == 0x0605 && (r[3].args[2] & 0xFFFF) == 0x07FF, "tld4 ptp offsets");
            CHECK(t.r[24] == 0xA3 && t.r[25] == 0xB3 && t.r[26] == 0xC3 && t.r[27] == 0xD3, "tld4 ptp results");
            Spirv("tld4_ptp", g);
        }
        CHECK(Refused(Build({TexV(0, false, 1, 3, false, 4, 2, 8, 1) | (u64{1} << 54)}), "cube"), "offsets on a cube refused");
    }
    { // TXD: coordinates in ra..; (array) layer with offsets << 16; rb..: dx0, dy0, dx1, dy1
        auto txd = [](bool aoffi, u32 mask, u32 dim, bool array, u32 rd, u32 ra, u32 rb, u32 h) {
            return (u64{0xde38} << 48) | (u64{h} << 36) | (u64{aoffi} << 35) | (u64{mask} << 31) | (u64{dim} << 29) | (u64{array} << 28) | (u64{rb} << 20) | (u64{ra} << 8) | rd | PT; };
        const u64 mov_layer = 0x010000000000f000ull | (u64{0x00350002} << 20) | 4 | PT; // MOV32I r4 = layer 2, offsets 0x35
        const ir::Program p = Build({txd(false, 0xF, 1, false, 20, 2, 8, 1), mov_layer, txd(true, 0x1, 1, true, 30, 2, 8, 2)});
        ir::ThreadState s; Fill(s); std::vector<Request> q;
        CHECK(Run(p, s, q) && q.size() == 2, "txd translates");
        if (q.size() == 2) {
            CHECK(q[0].info.lod == TexLod::Grad && q[0].info.grad_arg == 2 && q[0].args == (std::vector<u32>{0x1002, 0x1003, 0x1008, 0x1009, 0x100a, 0x100b}), "txd 2d operands");
            CHECK(q[1].info.array && q[1].info.offset_const && q[1].info.offset_value == 0x35 &&
                  q[1].args == (std::vector<u32>{0x1002, 0x1003, 2, 0x1008, 0x1009, 0x100a, 0x100b}), "txd array: layer low 16, offsets high 16");
        }
        Spirv("txd", p);
        CHECK(Refused(Build({txd(false, 0xF, 2, false, 20, 2, 8, 1)}), "3D or cube"), "txd 3d refused");
        const ir::Program o = Build({txd(true, 0x1, 1, true, 30, 2, 8, 2)});
        CHECK(o.unsupported.empty() && !o.tex.empty() && o.tex[0].offset_arg >= 0, "txd with a register offset");
        Spirv("txd register offset", o);
    }
    { const ir::Program lba = Build({TexV(6, false, 1, 1, false, 4, 2, 8, 1)}); CHECK(lba.unsupported.empty() && lba.tex.size() == 1 && lba.tex[0].lod == ir::TexLod::Bias, "tex lba: as .LB"); }
    { const auto g = Build({Tlds(6, 0, 4, 2, 3, RZ, 1)}); CHECK(!Refused(g, "multisample"), "tlds ms is translated"); }

    { // one handle as an image of two kinds, twice each: two textures
        const ir::Program two = Build({Texs(1, 0, 4, 2, 3, RZ, 1), Texs(10, 0, 4, 2, 3, RZ, 1), Texs(1, 0, 4, 2, 3, RZ, 1), Texs(10, 0, 4, 2, 3, RZ, 1)});
        CHECK(two.unsupported.empty() && two.textures.size() == 2 && two.textures.count(1) && two.textures.count(1 | ir::kHandleKindOne) && two.textures.at(1).dim == ir::TexDim::D2 && two.textures.at(1 | ir::kHandleKindOne).dim == ir::TexDim::D3, "handle used as 2D and 3D");
        CHECK(two.tex.size() == 4 && two.tex[0].handle == two.tex[2].handle && two.tex[1].handle == two.tex[3].handle, "each kind once");
        Spirv("one handle, two kinds", two);
    }
    { // a comparison read as a vector: the result three times, then 1
        const ir::Program p = Build({Texs(4, 5, 4, 2, 8, RZ, 1), Texs(6, 4, 10, 2, 8, 12, 1)}); // red and alpha; all four
        ir::ThreadState s; Fill(s); std::vector<Request> q;
        CHECK(Run(p, s, q) && q.size() == 2 && s.r[4] == 0xA0 && s.r[5] == B(1.0f) && s.r[10] == 0xB0 && s.r[11] == 0xB0 && s.r[12] == 0xB0 && s.r[13] == B(1.0f), "texs dc as a vector");
        Spirv("compare as a vector", p);
    }
    CHECK(Refused(Build({Texs(14, 0, 4, 2, 3, RZ, 1)}), "TEXS mode 14"), "texs mode 14");

    std::printf("shader textures: %d checks, %d failures (%d SPIR-V modules)\n", checks, failures, spirv_count);
    return failures ? 1 : 0;
}
