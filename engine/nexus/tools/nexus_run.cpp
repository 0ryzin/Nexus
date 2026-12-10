// SPDX-License-Identifier: GPL-3.0-or-later
// nexus_run: runs a guest program on NEXUS's own CPU, kernel and services, with no upstream-derived
// code involved: an NRO file, an ExeFS directory (main.npdm + NSO modules), or packaged content
// (.nca, .nsp, .xci) decrypted with the user's own keys file (--keys prod.keys, optionally
// --title-keys title.keys). Prints the guest's debug output (svcOutputDebugString) and why the run
// ended. Keys are only read, never printed.
// Usage: nexus_run <file.nro | exefs-dir | file.nca/.nsp/.xci> [--keys F] [--title-keys F] [--sd DIR] [--saves DIR] [--trace] [--stats]
//                  [--seed N] [--max-instructions N] [--aarch32] [--jit] [--sd DIR] [--saves DIR]
// (--aarch32 applies to NROs; an ExeFS takes the execution state from its NPDM.)
#include <cctype>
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
        std::fprintf(stderr, "usage: nexus_run <file.nro | exefs-dir | file.nca/.nsp/.xci> [--keys F] [--title-keys F] [--sd DIR] [--saves DIR] [--trace] [--stats] [--seed N] [--max-instructions N] [--aarch32] [--jit]\n");
        return 2;
    }
    bool trace = false, stats = false;
    std::string keys_path, title_keys_path;
    nexus::runtime::LaunchOptions opt;
    unsigned long long max = 2'000'000'000ull;
    for (int i = 2; i < argc; ++i) {
        if (!std::strcmp(argv[i], "--trace")) trace = true;
        else if (!std::strcmp(argv[i], "--stats")) stats = true;
        else if (!std::strcmp(argv[i], "--seed") && i + 1 < argc) opt.random_seed = std::strtoull(argv[++i], nullptr, 0);
        else if (!std::strcmp(argv[i], "--max-instructions") && i + 1 < argc) max = std::strtoull(argv[++i], nullptr, 0);
        else if (!std::strcmp(argv[i], "--aarch32")) aarch32 = true;
        else if (!std::strcmp(argv[i], "--jit")) opt.use_jit = true;
        else if (!std::strcmp(argv[i], "--keys") && i + 1 < argc) keys_path = argv[++i];
        else if (!std::strcmp(argv[i], "--sd") && i + 1 < argc) opt.sd_root = argv[++i];
        else if (!std::strcmp(argv[i], "--saves") && i + 1 < argc) opt.save_root = argv[++i];
        else if (!std::strcmp(argv[i], "--title-keys") && i + 1 < argc) title_keys_path = argv[++i];
    }
    auto read = [](const std::filesystem::path& p, std::vector<nexus::u8>& out) {
        std::ifstream f(p, std::ios::binary);
        if (!f) return false;
        out.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        return true;
    };
    const bool exefs = std::filesystem::is_directory(argv[1]);
    std::string ext = std::filesystem::path(argv[1]).extension().string();
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const bool content = ext == ".nca" || ext == ".nsp" || ext == ".xci";
    std::vector<nexus::u8> bytes;
    std::map<std::string, std::vector<nexus::u8>> files;
    if (exefs) {
        for (const auto& e : std::filesystem::directory_iterator(argv[1]))
            if (e.is_regular_file() && !read(e.path(), files[e.path().filename().string()])) { std::fprintf(stderr, "cannot read %s\n", e.path().string().c_str()); return 2; }
    } else if (!content && !read(argv[1], bytes)) {
        std::fprintf(stderr, "cannot open %s\n", argv[1]);
        return 2;
    }
    nexus::runtime::Runtime rt(opt);
    rt.kernel().on_debug_output = [](const nexus::kernel::Process&, std::string_view s) {
        std::fwrite(s.data(), 1, s.size(), stdout);
        std::fflush(stdout);
    };
    if (trace) rt.kernel().on_trace = [](std::string_view s) { std::fprintf(stderr, "[trace] %.*s\n", (int)s.size(), s.data()); };
    nexus::fs::KeySet keys;
    if (content) {
        std::vector<nexus::u8> text;
        if (keys_path.empty() || !read(keys_path, text)) { std::fprintf(stderr, "packaged content needs the user's keys file (--keys)\n"); return 2; }
        if (std::string e = keys.LoadText(std::string(text.begin(), text.end())); !e.empty()) { std::fprintf(stderr, "keys file: %s\n", e.c_str()); return 2; }
        if (!title_keys_path.empty()) {
            if (!read(title_keys_path, text)) { std::fprintf(stderr, "cannot read %s\n", title_keys_path.c_str()); return 2; }
            if (std::string e = keys.LoadTitleKeysText(std::string(text.begin(), text.end())); !e.empty()) { std::fprintf(stderr, "title keys file: %s\n", e.c_str()); return 2; }
        }
    }
    std::string load_error;
    if (content) load_error = rt.LoadContent(nexus::fs::FileStorage::Open(argv[1]), keys, "");
    else load_error = exefs ? rt.LoadExeFs(files, "") : rt.LoadNro(bytes, argv[1], aarch32);
    if (const std::string& e = load_error; !e.empty()) { std::fprintf(stderr, "load failed: %s\n", e.c_str()); return 2; }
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
