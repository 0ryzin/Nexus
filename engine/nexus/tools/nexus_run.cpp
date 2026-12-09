// SPDX-License-Identifier: GPL-3.0-or-later
// nexus_run: runs a guest program on NEXUS's own CPU, kernel and services, with no upstream-derived
// code involved: an NRO file, or an ExeFS directory (main.npdm + NSO modules). Prints the guest's
// debug output (svcOutputDebugString) and why the run ended.
// Usage: nexus_run <file.nro | exefs-dir> [--trace] [--stats] [--seed N] [--max-instructions N] [--aarch32] [--jit]
// (--aarch32 applies to NROs; an ExeFS takes the execution state from its NPDM.)
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <iterator>
#include <vector>

#include "runtime/runtime.h"

int main(int argc, char** argv) {
    bool aarch32 = false;
    if (argc < 2) {
        std::fprintf(stderr, "usage: nexus_run <file.nro | exefs-dir> [--trace] [--stats] [--seed N] [--max-instructions N] [--aarch32] [--jit]\n");
        return 2;
    }
    bool trace = false, stats = false;
    nexus::runtime::LaunchOptions opt;
    unsigned long long max = 2'000'000'000ull;
    for (int i = 2; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--trace")) trace = true;
        else if (!std::strcmp(argv[i], "--stats")) stats = true;
        else if (!std::strcmp(argv[i], "--seed") && i + 1 < argc) opt.random_seed = std::strtoull(argv[++i], nullptr, 0);
        else if (!std::strcmp(argv[i], "--max-instructions") && i + 1 < argc) max = std::strtoull(argv[++i], nullptr, 0);
        else if (!std::strcmp(argv[i], "--aarch32")) aarch32 = true;
        else if (!std::strcmp(argv[i], "--jit")) opt.use_jit = true;
    }
    auto read = [](const std::filesystem::path& p, std::vector<nexus::u8>& out) {
        std::ifstream f(p, std::ios::binary);
        if (!f) return false;
        out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        return true;
    };
    const bool exefs = std::filesystem::is_directory(argv[1]);
    std::vector<nexus::u8> bytes;
    std::map<std::string, std::vector<nexus::u8>> files;
    if (exefs) {
        for (const auto& e : std::filesystem::directory_iterator(argv[1]))
            if (e.is_regular_file() && !read(e.path(), files[e.path().filename().string()])) { std::fprintf(stderr, "cannot read %s\n", e.path().string().c_str()); return 2; }
    } else if (!read(argv[1], bytes)) {
        std::fprintf(stderr, "cannot open %s\n", argv[1]);
        return 2;
    }
    nexus::runtime::Runtime rt(opt);
    rt.kernel().on_debug_output = [](const nexus::kernel::Process&, std::string_view s) {
        std::fwrite(s.data(), 1, s.size(), stdout);
        std::fflush(stdout);
    };
    if (trace) rt.kernel().on_trace = [](std::string_view s) { std::fprintf(stderr, "[trace] %.*s\n", (int)s.size(), s.data()); };
    if (std::string e = exefs ? rt.LoadExeFs(files, "") : rt.LoadNro(bytes, argv[1], aarch32); !e.empty()) { std::fprintf(stderr, "load failed: %s\n", e.c_str()); return 2; }
    const auto r = rt.Run(max);
    if (stats) {
        const auto& n = rt.kernel().svc_counts();
        for (nexus::u32 i = 0; i < n.size(); ++i)
            if (n[i]) std::fprintf(stderr, "svc 0x%02x %-28s %llu\n", i, nexus::kernel::SvcName(i), (unsigned long long)n[i]);
    }
    const char* kinds[] = {"all processes exited", "stopped", "deadlock", "instruction limit reached"};
    std::fprintf(stderr, "nexus_run: %s after %llu guest instructions%s%s\n", kinds[r.kind], (unsigned long long)r.instructions,
                 r.message.empty() ? "" : ": ", r.message.c_str());
    return r.kind == nexus::kernel::RunResult::AllExited ? 0 : 1;
}
