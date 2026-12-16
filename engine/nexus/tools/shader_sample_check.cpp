// SPDX-License-Identifier: GPL-3.0-or-later
// Translates real Maxwell shader programs and reports, per program, whether NEXUS translates it and
// every instruction it does not. Programs that translate are emitted as SPIR-V (written to
// --spirv=<dir> for spirv-val). Inputs are deko3d shader modules (.dksh: the regression samples in
// tests/shader_samples) or raw programs (.bin: the 80-byte shader program header, then the code).
// Everything stays on this computer: the tool reads files and writes files, nothing else.
//
//   shader_sample_check [--spirv=<dir>] [--expect=<file>] <file>...
// --expect: lines "<name> translated" or "<name> unsupported". A ratchet: the run fails when a program
// expected to translate does not (a regression) or has no entry; a program expected unsupported
// that now translates is reported as progress to record in the file.
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "gpu/shader/cache.h"
#include "gpu/shader/translate.h"

using namespace nexus;
using namespace nexus::gpu::shader;

namespace {

std::vector<u8> ReadFile(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return std::vector<u8>((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
}
u32 U32At(const std::vector<u8>& d, size_t at) { u32 v = 0; if (at + 4 <= d.size()) std::memcpy(&v, d.data() + at, 4); return v; }

struct Program {
    std::string name;
    std::vector<u8> guest; // header + code
    std::vector<u32> constbuf1; // compiler constant data (constant buffer 1 in deko3d's numbering)
};

// deko3d module: DkshHeader {magic, header_sz, control_sz, code_sz, programs_off, num_programs},
// then DkshProgramHeader {type, entrypoint, num_gprs, constbuf1_off, constbuf1_sz, ...}; the code
// section follows the control section. A graphics program's header is at entrypoint (0x30) and
// its code at 0x80.
bool ParseDksh(const std::string& name, const std::vector<u8>& d, std::vector<Program>& out, std::string& err) {
    if (U32At(d, 0) != 0x48534B44) { err = "not a DKSH file"; return false; }
    const u32 control = U32At(d, 8), code = U32At(d, 12), progs = U32At(d, 16), count = U32At(d, 20);
    if (control + code > d.size()) { err = "truncated"; return false; }
    static const char* kType[] = {"vert", "frag", "geom", "tesc", "tese", "comp"};
    for (u32 k = 0; k < count; ++k) {
        const size_t ph = progs + k * 64; // the program header's size in UAM's dksh.h (64 bytes)
        const u32 type = U32At(d, ph), entry = U32At(d, ph + 4), cb_off = U32At(d, ph + 12), cb_sz = U32At(d, ph + 16);
        if (type > 5) { err = "bad program type"; return false; }
        Program p;
        p.name = name + ":" + kType[type];
        if (type == 5) { p.guest.clear(); out.push_back(p); continue; } // compute: no header
        const size_t start = control + entry;
        const size_t end = cb_sz ? control + cb_off : control + code;
        if (start + 80 > d.size() || end > d.size() || end < start) { err = "bad program bounds"; return false; }
        p.guest.assign(d.begin() + static_cast<long>(start), d.begin() + static_cast<long>(end));
        for (u32 w = 0; w < cb_sz / 4; ++w) p.constbuf1.push_back(U32At(d, control + cb_off + 4 * w));
        out.push_back(std::move(p));
    }
    return true;
}

std::string Base(const std::string& p) { const size_t s = p.find_last_of('/'); return s == std::string::npos ? p : p.substr(s + 1); }

} // namespace

int main(int argc, char** argv) {
    std::string spirv_dir, expect_file;
    std::vector<Program> programs;
    int bad_files = 0;
    for (int a = 1; a < argc; ++a) {
        const std::string arg = argv[a];
        if (arg.rfind("--spirv=", 0) == 0) { spirv_dir = arg.substr(8); continue; }
        if (arg.rfind("--expect=", 0) == 0) { expect_file = arg.substr(9); continue; }
        const std::vector<u8> d = ReadFile(arg);
        std::string err;
        if (arg.size() > 5 && arg.substr(arg.size() - 5) == ".dksh") {
            if (!ParseDksh(Base(arg), d, programs, err)) { std::printf("%s: %s\n", arg.c_str(), err.c_str()); ++bad_files; }
        } else {
            programs.push_back({Base(arg), d, {}});
        }
    }
    std::map<std::string, std::string> expect;
    if (!expect_file.empty()) {
        std::ifstream f(expect_file);
        for (std::string line; std::getline(f, line);) {
            if (line.empty() || line[0] == '#') continue;
            const size_t sp = line.find(' ');
            expect[line.substr(0, sp)] = line.substr(sp + 1);
        }
    }
    int translated = 0, mismatched = 0;
    std::map<std::string, int> missing; // unsupported reason (without the offset) -> programs
    for (const Program& p : programs) {
        std::string result;
        if (p.guest.empty()) {
            result = "unsupported compute programs are not translated yet";
        } else {
            u32 words[20];
            std::memcpy(words, p.guest.data(), 80);
            ShaderHeader h;
            const std::string herr = ParseShaderHeader(words, h);
            const u8* code = p.guest.data() + 80;
            const u32 size = static_cast<u32>(p.guest.size() - 80);
            CodeReader read = [code, size](u32 o, u64& w) { if (o + 8 > size) return false; std::memcpy(&w, code + o, 8); return true; };
            ir::Program ir = herr.empty() ? Translate(BuildCfg(read, 8, size), read, h) : ir::Program{};
            if (!herr.empty()) result = "unsupported shader header: " + herr;
            else if (!ir.Translated()) {
                result = "unsupported " + ir.unsupported[0].what;
                std::set<std::string> seen;
                std::printf("%s: %zu unsupported\n", p.name.c_str(), ir.unsupported.size());
                for (const auto& u : ir.unsupported) {
                    std::printf("    %s\n", u.what.c_str());
                    std::string key = u.what;
                    if (size_t at = key.find(" at 0x"); at != std::string::npos) key.erase(at, key.find(':', at) - at);
                    if (seen.insert(key).second) ++missing[key];
                }
            } else {
                const SpirvStage stage = h.shader_type == ShaderType::Pixel ? SpirvStage::Fragment
                                         : h.shader_type == ShaderType::Geometry ? SpirvStage::Geometry
                                         : h.shader_type == ShaderType::TessellationInit ? SpirvStage::TessControl
                                         : h.shader_type == ShaderType::Tessellation ? SpirvStage::TessEval : SpirvStage::Vertex;
                const CompiledShader c = CompileGraphics(stage, p.guest, StageInterface{}, DenormMode::Preserve);
                if (!c.Ok()) result = "unsupported " + c.error;
                else {
                    result = "translated";
                    ++translated;
                    if (!spirv_dir.empty()) {
                        std::string n = p.name;
                        for (char& ch : n) if (ch == ':' || ch == '.') ch = '_';
                        if (FILE* f = std::fopen((spirv_dir + "/" + n + ".spv").c_str(), "wb")) { std::fwrite(c.spirv.data(), 4, c.spirv.size(), f); std::fclose(f); }
                    }
                }
            }
        }
        std::printf("%s: %s\n", p.name.c_str(), result.c_str());
        if (!expect_file.empty()) {
            auto it = expect.find(p.name);
            if (it == expect.end()) { ++mismatched; std::printf("  EXPECTED: (no entry)\n"); }
            else if (it->second == "translated" && result != "translated") { ++mismatched; std::printf("  REGRESSION: expected to translate\n"); }
            else if (it->second != "translated" && result == "translated") std::printf("  PROGRESS: now translates; record it in the expectations file\n");
        }
    }
    std::printf("shader_sample_check: %zu programs, %d translated; missing features by program count:\n", programs.size(), translated);
    for (auto& [k, n] : missing) std::printf("  %3d  %s\n", n, k.c_str());
    return (bad_files || mismatched) ? 1 : 0;
}
