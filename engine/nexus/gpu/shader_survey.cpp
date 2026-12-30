// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS: a look through the shaders the user's NEXUS Engine has collected of a game. Original NEXUS code; the layout of the
// file is the one docs/SHADERS.md and app/shadercache.go describe, that of a program's record was found in Lichii's source
// (video_core/shader_cache_v2/records: facts, see docs/research/LICHII.md).
#include "gpu/shader_survey.h"

#include <algorithm>
#include <cstring>
#include <exception>
#include <fstream>
#include <set>
#include <vector>

#include "common/paths.h"
#include "gpu/shader/ampere.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <pthread.h>
#include <sched.h>
#endif

namespace nexus::gpu {

void OnlyWhenIdle() {
#if defined(_WIN32)
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_IDLE);
#elif defined(SCHED_IDLE)
    sched_param p{};
    pthread_setschedparam(pthread_self(), SCHED_IDLE, &p);
#endif
}

namespace {

constexpr u32 kRecordMagic = 0x5243584C, kProgram = 1, kMaxPayload = 256u << 20;
constexpr size_t kFileHeader = 32, kRecordHeader = 24, kRecordHash = 8;
constexpr size_t kFixed = 4 + 1 + 1 + 2 + 7 * 4 + 4 * 8; // a program's record up to its header of 80 bytes

template <class T>
T At(const u8* p) { T v; std::memcpy(&v, p, sizeof v); return v; }

u32 Crc(const u8* p, size_t n) {
    u32 c = ~0u;
    for (size_t k = 0; k < n; ++k) {
        c ^= p[k];
        for (int b = 0; b < 8; ++b) c = c >> 1 ^ (c & 1 ? 0xEDB88320u : 0);
    }
    return ~c;
}

// "instruction 0x83b at 0xac0: a matrix instruction, not translated yet (and 93 more)" -> what it is, without where
std::string Reason(std::string s) {
    if (const size_t more = s.rfind(" (and "); more != std::string::npos) s.resize(more);
    if (const size_t at = s.find(" at 0x"); at != std::string::npos) {
        size_t end = at + 6;
        while (end < s.size() && std::isxdigit(static_cast<unsigned char>(s[end]))) ++end;
        s.erase(at, end - at);
    }
    return s;
}

} // namespace

std::string ShaderSurvey::Text() const {
    if (!error.empty()) return error + "\n";
    std::string out = std::to_string(translated) + " of " + std::to_string(programs) + " programs can be translated; " + std::to_string(of_draw) + " need values of a draw (jump tables)" +
                      (damaged ? "; " + std::to_string(damaged) + " damaged records" : "") + (finished ? "" : "; not finished: the game was closed") + "\n";
    std::vector<std::pair<u32, std::string>> all;
    for (const auto& [why, n] : reasons) all.push_back({n, why});
    std::sort(all.begin(), all.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (const auto& [n, why] : all) out += std::to_string(n) + "  " + why + "\n";
    return out;
}

ShaderSurvey SurveyShaders(const std::string& path, const shader::CacheConfig& config, const std::atomic<bool>& stop) {
    ShaderSurvey s;
    std::ifstream f(PathOf(path), std::ios::binary);
    u8 head[kFileHeader];
    if (!f.read(reinterpret_cast<char*>(head), sizeof head) || std::memcmp(head, "LXSHCACH", 8) != 0 || At<u32>(head + 8) != 2 || At<u32>(head + 24) != Crc(head, 24)) {
        s.error = "not a shader cache this engine can read";
        return s;
    }
    std::set<u64> seen;
    std::vector<u8> d, guest;
    for (u64 at = At<u32>(head + 12); !stop;) {
        u8 h[kRecordHeader];
        f.clear();
        f.seekg(static_cast<std::streamoff>(at));
        if (!f.read(reinterpret_cast<char*>(h), sizeof h)) { s.finished = true; break; }
        const u32 size = At<u32>(h + 8);
        if (At<u32>(h) != kRecordMagic || At<u32>(h + 20) != Crc(h, 20) || size > kMaxPayload) { ++s.damaged; at += 8; if (s.damaged > 100000) { s.finished = true; break; } continue; }
        at += (kRecordHeader + u64{size} + kRecordHash + 7) / 8 * 8;
        if (At<u16>(h + 4) != kProgram || !seen.insert(At<u64>(h + 12)).second) continue;
        d.resize(size);
        if (!f.read(reinterpret_cast<char*>(d.data()), size)) { s.finished = true; break; }
        if (size < kFixed + 80 || At<u32>(d.data()) != 1) { ++s.damaged; continue; }
        const bool compute = d[4] == 1;
        const u32 stage = At<u32>(&d[8]), count = At<u32>(&d[24]);
        constexpr shader::SpirvStage kStages[5] = {shader::SpirvStage::Vertex, shader::SpirvStage::TessControl, shader::SpirvStage::TessEval, shader::SpirvStage::Geometry, shader::SpirvStage::Fragment};
        if (!count) continue; // (a program of the first Switch: it has no code of the new kind)
        if (count > (size - kFixed - 80) / 16) { ++s.damaged; continue; }
        ++s.programs;
        const bool task = !compute && stage == 7, mesh = !compute && stage == 8;
        if (!compute && stage >= 5 && !task && !mesh) { ++s.reasons["a program of another kind"]; continue; }
        guest.assign(compute ? 0 : shader::kAmpereHeader, 0);
        if (!compute) std::memcpy(guest.data(), &d[kFixed], 80);
        guest.insert(guest.end(), &d[kFixed + 80], &d[kFixed + 80] + size_t{count} * 16);
        shader::StageInterface face;
        face.ampere = true;
        face.direct_images = config.direct_images;
        face.compute_local_bytes = compute ? 0x4000 : 0;
        face.compute_shared_bytes = compute ? 0x8000 : 0;
        if (task || mesh) face.mesh = {mesh ? 256u : 0u, mesh ? 256u : 0u, 3, 32, 4096, 0, {}}; // (what the draw would tell: something that fits)
        std::string why;
        try {
            why = shader::CompileGraphics(compute ? shader::SpirvStage::Compute : task ? shader::SpirvStage::Task : mesh ? shader::SpirvStage::Mesh : kStages[stage], guest, face, config.denorm).error;
        } catch (const std::exception& e) { why = std::string("the compiler failed: ") + e.what(); }
        if (why.empty()) ++s.translated;
        else if (why.find("jump table") != std::string::npos || why.find("BRX") != std::string::npos) ++s.of_draw;
        else ++s.reasons[(task ? "a task program: " : mesh ? "a mesh program: " : "") + Reason(why)];
    }
    return s;
}

} // namespace nexus::gpu
