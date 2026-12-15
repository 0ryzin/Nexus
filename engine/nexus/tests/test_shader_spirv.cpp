// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS SPIR-V generation: modules for programs covering every block end, every IR opcode the
// translator produces, constant buffers and predicates pass NEXUS's structural check; with
// NEXUS_SPIRV_OUT=<dir> they are written out for spirv-val (run in CI).
#include <cstdio>
#include <cstdlib>
#include <string>

#include "gpu/shader/spirv.h"
#include "gpu/shader/translate.h"
#include "shader_asm.h"

using namespace nexus::gpu::shader;
using nexus::u32;
using nexus::u64;
using shader_asm::Asm;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

static u64 Top(u32 t) { return u64{t} << 48; }
static u64 R(u32 rd, u32 ra, u32 rb) { return rd | (u64{ra} << 8) | (u64{rb} << 20) | (u64{7} << 16); }

static void Emit(const char* name, Asm& a, bool expect_ok = true) {
    const auto w = a.Finish();
    auto read = [w](u32 o, u64& v) { if (o / 8 >= w.size()) return false; v = w[o / 8]; return true; };
    const Cfg cfg = BuildCfg(read, 8, static_cast<u32>(w.size() * 8));
    const ir::Program p = Translate(cfg, read);
    const SpirvResult r = EmitSpirv(p, SpirvStage::TestCompute);
    if (!expect_ok) { CHECK(!r.error.empty() && r.words.empty(), "%s should be refused", name); return; }
    CHECK(r.error.empty(), "%s: %s", name, r.error.c_str());
    const std::string s = CheckSpirvStructure(r.words);
    CHECK(s.empty(), "%s structure: %s", name, s.c_str());
    if (const char* dir = std::getenv("NEXUS_SPIRV_OUT")) {
        const std::string path = std::string(dir) + "/" + name + ".spv";
        if (FILE* f = std::fopen(path.c_str(), "wb")) { std::fwrite(r.words.data(), 4, r.words.size(), f); std::fclose(f); }
    }
}

int main() {
    { Asm a; a.Exit(); Emit("exit_only", a); }
    { // every arithmetic opcode the translator emits
        Asm a;
        a.Emit(Top(0x5c58) | R(3, 1, 2) | (u64{1} << 48) | (u64{1} << 49) | (u64{1} << 50)); // fadd neg abs sat
        a.Emit(Top(0x4c58) | R(3, 1, 0) | (u64{1} << 34) | (u64{4} << 20));                  // fadd c1[0x10]
        a.Emit(Top(0x5980) | R(4, 1, 2) | (u64{3} << 39));                                     // ffma
        a.Emit(Top(0x5c60) | R(3, 1, 2) | (u64{2} << 39));                                     // fmnmx P2
        for (u32 fn : {3u, 4u, 5u, 8u}) a.Emit(Top(0x5080) | R(5, 1, 0) | (u64{fn} << 20));   // mufu
        for (u32 c = 0; c < 16; ++c) a.Emit(Top(0x5bb0) | R(0, 1, 2) | (1u << 3) | 2 | (u64{c} << 48) | (u64{7} << 39)); // fsetp
        for (u32 c = 0; c < 8; ++c) a.Emit(Top(0x5b60) | R(0, 1, 2) | (3u << 3) | 4 | (u64{c} << 49) | (u64{c & 1} << 48) | (u64{c % 3} << 45) | (u64{1} << 39)); // isetp
        a.Emit(Top(0x5c10) | R(6, 1, 2) | (u64{1} << 48));                                     // iadd -b
        a.Emit(Top(0x0400) | R(6, 6, 0) | (u64{0xFF} << 20) | (u64{2} << 53) | (u64{1} << 55)); // lop32i
        a.Emit(Top(0x5ca0) | R(7, 1, 2) | (u64{3} << 39) | (u64{1} << 42));                    // sel !P3
        a.Emit(Top(0x4c98) | R(8, 0, 0) | (u64{2} << 34) | (u64{9} << 20) | (u64{0xF} << 39)); // mov c2[0x24]
        a.Mov32i(9, 0x12345678, 1);                                                             // @P1 mov32i
        a.Exit();
        Emit("alu", a);
    }
    { // if / else through SSY and SYNC
        Asm a; a.Ssy("j"); a.Bra("e", 0); a.Mov32i(1, 1); a.Sync(); a.Label("e"); a.Mov32i(1, 2); a.Sync(); a.Label("j"); a.Exit();
        Emit("if_else", a);
    }
    { // loop, conditional exit and kill
        Asm a; a.Pbk("o"); a.Label("l"); a.Emit(Top(0x1c00) | R(1, 1, 0) | (u64{1} << 20));
        a.Emit(Top(0x3660) | R(0, 1, 0) | 7 | (u64{1} << 48) | (u64{4} << 49) | (u64{10} << 20) | (u64{7} << 39));
        a.Brk(0); a.Exit(2); a.Kil(3, true); a.Bra("l"); a.Label("o"); a.Exit();
        Emit("loop", a);
    }
    { Asm a; a.Emit(0xdeb8000000070000ull); a.Exit(); Emit("untranslated", a, false); }
    std::printf("shader spirv: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
