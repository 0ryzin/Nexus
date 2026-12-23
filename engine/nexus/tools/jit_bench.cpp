// SPDX-License-Identifier: GPL-3.0-or-later
// Recompiler benchmark: each workload (tools/jit_bench_programs.inc, assembled by llvm-mc) runs to
// completion on the interpreter and on the Jit from the same state. The final states must match
// (the timing is meaningless otherwise). Reports guest instructions per second for both, the
// speed-up, translation cost and cache statistics. Times are wall-clock on this host, best of 3.
//   jit_bench [iterations]
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "jit/jit.h"

using namespace nexus;
using namespace nexus::cpu;

namespace {
struct Workload { const char* name; int isa; std::vector<u32> code; }; // isa: 0 AArch64, 1 A32, 2 T32
const Workload kWorkloads[] = {
#include "jit_bench_programs.inc"
};
constexpr u64 kBase = 0x100000, kSize = 0x100000;

void Init(State& s, u64 iters, int isa) {
    s = State{};
    if (isa) {
        s.aarch32 = true;
        s.thumb = isa == 2;
        s.pc = kBase;
        s.x[1] = 0x7F4A7C15u;
        s.x[8] = iters;
        s.x[9] = kBase + 0x40000;
        s.x[10] = kBase + 0x80000;
        s.x[13] = kBase + 0xC0000;
        return;
    }
    s.pc = kBase;
    s.x[1] = 0x9E3779B97F4A7C15ull;
    s.x[20] = iters;
    s.x[21] = kBase + 0x40000; // source buffer (4 KiB windows)
    s.x[22] = kBase + 0x80000; // destination
    s.vreg[1][0] = 0x3FF0000000000001ull;
}
} // namespace

int main(int argc, char** argv) {
    const u64 iters = argc > 1 ? std::strtoull(argv[1], nullptr, 0) : 2000000;
    int bad = 0;
    std::printf("%-14s %14s %14s %8s %10s %9s %9s %8s %9s\n", "workload", "interp MIPS", "jit MIPS", "speedup", "insts", "blocks", "hit rate", "compile", "fallback");
    for (const Workload& w : kWorkloads) {
        double best_i = 1e30, best_j = 1e30;
        State end_i, end_j;
        u64 n_i = 0, n_j = 0;
        jit::JitStats st{};
        for (int rep = 0; rep < 3; ++rep) {
            {
                FlatMemory m(kBase, kSize);
                m.Write(kBase, w.code.data(), w.code.size() * 4);
                auto run = [&](auto& in) {
                    Init(in.state(), iters, w.isa);
                    const auto t0 = std::chrono::steady_clock::now();
                    const HaltInfo h = in.Run(~0ull);
                    best_i = std::min(best_i, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
                    if (h.reason != Halt::Brk) { std::printf("%s: interpreter stopped with %d\n", w.name, int(h.reason)); bad = 1; }
                    end_i = in.state(); n_i = in.instructions();
                };
                if (w.isa) { A32Interpreter in(m); run(in); }
                else { Interpreter in(m); run(in); }
            }
            {
                FlatMemory m(kBase, kSize);
                m.Write(kBase, w.code.data(), w.code.size() * 4);
                jit::Jit j(m);
                Init(j.state(), iters, w.isa);
                const auto t0 = std::chrono::steady_clock::now();
                const HaltInfo h = j.Run(~0ull);
                best_j = std::min(best_j, std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count());
                if (h.reason != Halt::Brk) { std::printf("%s: jit stopped with %d\n", w.name, int(h.reason)); bad = 1; }
                end_j = j.state(); n_j = j.instructions(); st = j.stats();
            }
        }
        if (n_i != n_j || std::memcmp(end_i.x, end_j.x, sizeof end_i.x) || end_i.pc != end_j.pc || std::memcmp(end_i.vreg, end_j.vreg, sizeof end_i.vreg)) {
            std::printf("%s: interpreter and jit disagree: timing discarded\n", w.name);
            bad = 1;
            continue;
        }
        const double hit = st.cache_hits + st.cache_misses ? 100.0 * st.cache_hits / (st.cache_hits + st.cache_misses) : 0;
        std::printf("%-14s %14.1f %14.1f %7.1fx %10llu %9llu %8.2f%% %6.2fms %8.1f%%\n", w.name, n_i / best_i / 1e6, n_j / best_j / 1e6, best_i / best_j,
                    (unsigned long long)n_i, (unsigned long long)st.blocks_compiled, hit, st.compile_seconds * 1e3,
                    n_j ? 100.0 * st.interp_fallback_insts / n_j : 0.0);
        std::printf("%-14s compiled %llu guest insts -> %llu IR insts, %llu host bytes (%.1f bytes/guest inst), %.0f blocks/s compiled\n", "",
                    (unsigned long long)st.guest_insts_compiled, (unsigned long long)st.ir_insts, (unsigned long long)st.host_bytes,
                    st.guest_insts_compiled ? double(st.host_bytes) / st.guest_insts_compiled : 0.0,
                    st.compile_seconds > 0 ? st.blocks_compiled / st.compile_seconds : 0.0);
    }
    return bad;
}
