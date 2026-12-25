// SPDX-License-Identifier: GPL-3.0-or-later
// Loops and selections made of random graphs of blocks take the same way through them as the graph does.
// Original NEXUS code. With a folder as argument the modules are written there (for spirv-val).
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <functional>
#include <random>
#include <string>

#include "gpu/shader/spirv.h"
#include "gpu/shader/structure.h"

using namespace nexus;
using namespace nexus::gpu::shader;
using E = Block::End;

static int g_checks = 0, g_fails = 0;
#define CHECK(c, ...) do { ++g_checks; if (!(c)) { ++g_fails; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

// The nth decision, whatever the block: both ways of walking ask in the same order.
struct Decisions {
    u32 seed, n = 0;
    u32 Next() { u32 h = seed * 2654435761u + ++n * 40503u; h ^= h >> 15; h *= 2246822519u; return h ^ h >> 13; }
};
constexpr size_t kLong = 400;

static std::vector<u32> WalkGraph(const ir::Program& p, u32 seed) {
    Decisions d{seed};
    std::vector<u32> way;
    for (u32 b = 0; way.size() < kLong;) {
        way.push_back(b);
        const ir::Block& k = p.blocks[b];
        switch (k.end) {
        case E::Exit: way.push_back(1000); return way;
        case E::Kill: way.push_back(1001); return way;
        case E::Jump: b = k.target; break;
        case E::Fallthrough: b = k.fallthrough; break;
        case E::CondJump: b = k.target == k.fallthrough || d.Next() & 1 ? k.target : k.fallthrough; break;
        case E::CondExit: if (d.Next() & 1) { way.push_back(1000); return way; } b = k.fallthrough; break;
        case E::CondKill: if (d.Next() & 1) { way.push_back(1001); return way; } b = k.fallthrough; break;
        case E::Switch: {
            if (k.has_fallthrough && std::all_of(k.cases.begin(), k.cases.end(), [&](auto c) { return c.second == k.fallthrough; })) { b = k.fallthrough; break; } // no decision
            const u32 v = d.Next() % 6;
            bool found = false;
            for (auto [value, to] : k.cases) if (value == v) { b = to; found = true; break; }
            if (found) break;
            if (!k.has_fallthrough) { way.push_back(1000); return way; }
            b = k.fallthrough;
        }
        }
    }
    return way;
}

static std::vector<u32> WalkShape(const ir::Program& p, const std::vector<ShapeEvent>& s, u32 seed, bool& sound) {
    Decisions d{seed};
    std::vector<u32> way;
    using K = ShapeEvent;
    auto skip = [&](size_t e, K::Kind open, K::Kind a, K::Kind b) { // to the next a or b of this level
        for (u32 depth = 0;; ++e) {
            if (s[e].kind == open) ++depth;
            else if (depth == 0 && (s[e].kind == a || s[e].kind == b)) return e;
            else if (s[e].kind == b) --depth;
        }
    };
    std::vector<size_t> loops;
    auto same = [&](const ir::Block& a, E end) { return a.end == end; };
    for (size_t e = 0; e < s.size() && way.size() < kLong; ++e) {
        switch (s[e].kind) {
        case K::Code: way.push_back(s[e].at); break;
        case K::If: {
            const ir::Block& b = p.blocks[s[e].at];
            sound = sound && way.back() == s[e].at && (same(b, E::CondJump) || same(b, E::CondExit) || same(b, E::CondKill));
            if (!(d.Next() & 1)) e = skip(e + 1, K::If, K::Else, K::EndIf);
            break;
        }
        case K::Else: e = skip(e + 1, K::If, K::EndIf, K::EndIf); sound = sound && s[e].at; break;
        case K::EndIf: case K::EndSwitch: sound = sound && s[e].at; break;
        case K::Switch: {
            const u32 v = d.Next() % 6;
            size_t other = 0, hit = 0;
            for (size_t k = skip(e + 1, K::Switch, K::Case, K::EndSwitch); s[k].kind == K::Case; k = skip(k + 1, K::Switch, K::Case, K::EndSwitch)) {
                if (s[k].other) other = k;
                for (u32 x : s[k].values) if (x == v) hit = k;
            }
            sound = sound && (hit || other);
            e = hit ? hit : other;
            break;
        }
        case K::Case: e = skip(e, K::Switch, K::EndSwitch, K::EndSwitch); sound = sound && s[e].at; break;
        case K::Loop: loops.push_back(e); break;
        case K::EndLoop: case K::Continue: e = loops.back(); break;
        case K::Break: e = skip(loops.back() + 1, K::Loop, K::EndLoop, K::EndLoop); loops.pop_back(); sound = sound && s[e].at; break;
        case K::Exit: way.push_back(1000); return way;
        case K::Kill: way.push_back(1001); return way;
        }
    }
    return way;
}

int main(int argc, char** argv) {
    std::mt19937 rnd(7);
    auto r = [&](u32 n) { return static_cast<u32>(rnd() % n); };
    int shaped = 0, tabled = 0, written = 0;
    // graphs as programs have them: nested statements, with early exits, breaks and conditions of several parts
    auto nested = [&](ir::Program& p) {
        std::vector<ir::Block>& b = p.blocks;
        auto block = [&] { b.emplace_back(); b.back().begin = static_cast<u32>(b.size() - 1); return static_cast<u32>(b.size() - 1); };
        std::function<u32(u32, int, u32, u32)> make = [&](u32 next, int depth, u32 brk, u32 cont) -> u32 { // the first block of statements that lead to `next`
            const u32 k = block(), what = depth ? r(9) : r(2);
            switch (what) {
            default: b[k].end = E::Jump; b[k].target = next; return k;
            case 2: { const u32 t = make(next, depth - 1, brk, cont); b[k].end = E::CondJump; b[k].target = t; b[k].fallthrough = next; return k; }
            case 3: { const u32 t = make(next, depth - 1, brk, cont), f = make(next, depth - 1, brk, cont); b[k].end = E::CondJump; b[k].target = t; b[k].fallthrough = f; return k; }
            case 4: { const u32 body = make(k, depth - 1, next, k); b[k].end = r(4) ? E::CondJump : E::Fallthrough; b[k].target = next; b[k].fallthrough = body; return k; }
            case 5: { const u32 f = make(next, depth - 1, brk, cont); b[k].end = r(2) ? E::CondExit : E::CondKill; b[k].fallthrough = f; return k; }
            case 6: { const u32 f = make(next, depth - 1, brk, cont); b[k].end = E::CondJump; b[k].target = r(2) ? brk : cont; b[k].fallthrough = f; return k; }
            case 7: { // a switch
                b[k].end = E::Switch;
                std::vector<std::pair<u32, u32>> cases;
                for (u32 v = 0; v < 1 + r(4); ++v) cases.push_back({v, r(3) ? make(next, depth - 1, brk, cont) : next});
                b[k].cases = cases;
                b[k].has_fallthrough = r(3) != 0;
                b[k].fallthrough = next;
                return k;
            }
            case 8: { // a && b, a || b
                const u32 t = make(next, depth - 1, brk, cont), f = make(next, depth - 1, brk, cont), second = block();
                b[k].end = b[second].end = E::CondJump;
                b[k].target = r(2) ? t : f; b[k].fallthrough = second;
                b[second].target = t; b[second].fallthrough = f;
                return k;
            }
            }
        };
        block(); // (the first)
        const u32 end = block();
        b[end].end = E::Exit;
        const u32 last = make(end, 2, end, end), first = make(last, 4, end, end);
        b[0].end = E::Fallthrough;
        b[0].fallthrough = first;
    };
    for (int t = 0; t < 6000; ++t) {
        ir::Program p;
        const bool wild = t % 2;
        if (wild) {
            const u32 n = 2 + r(9);
            for (u32 k = 0; k < n; ++k) {
                ir::Block b;
                b.begin = k;
                b.end = static_cast<E>(r(8));
                b.target = r(n);
                b.fallthrough = r(4) ? std::min(k + 1, n - 1) : r(n);
                b.has_fallthrough = r(2);
                if (b.end == E::Switch) for (u32 v = 0; v < 1 + r(4); ++v) b.cases.push_back({r(5), r(n)});
                p.blocks.push_back(b);
            }
        } else nested(p);
        const std::vector<ShapeEvent> s = Structure(p);
        ++(s.empty() ? tabled : shaped);
        if (!wild && t < 3000 && t % 10 == 0) CHECK(!s.empty() || p.blocks.size() > 12, "a small nested program has a shape (%d, %zu blocks)", t, p.blocks.size());
        for (u32 seed = 1; !s.empty() && seed <= 12; ++seed) {
            bool sound = true;
            const std::vector<u32> a = WalkGraph(p, seed + static_cast<u32>(t) * 100), b = WalkShape(p, s, seed + static_cast<u32>(t) * 100, sound);
            CHECK(sound && a == b, "graph %d, way %u: the shape goes another way", t, seed);
        }
        // as SPIR-V: conditions of registers
        for (ir::Block& b : p.blocks) {
            auto put = [&](ir::Opcode op, ir::Type type, u32 imm, std::vector<u32> args) {
                ir::Inst i{};
                i.op = op; i.type = type; i.imm = imm; i.nargs = static_cast<decltype(i.nargs)>(args.size());
                for (size_t k = 0; k < args.size(); ++k) i.args[k] = args[k];
                p.insts.push_back(i);
                b.code.push_back(static_cast<u32>(p.insts.size() - 1));
                return b.code.back();
            };
            const u32 v = put(ir::Opcode::GetReg, ir::Type::U32, 1, {}), one = put(ir::Opcode::Imm, ir::Type::U32, 1, {});
            put(ir::Opcode::SetReg, ir::Type::Void, 1, {put(ir::Opcode::IAdd, ir::Type::U32, 0, {v, one})});
            b.cond = b.end == E::Switch ? v : put(ir::Opcode::GetPred, ir::Type::U1, 1, {});
        }
        p.regs_used[1] = true;
        p.preds_used[1] = true;
        for (SpirvStage stage : {SpirvStage::Compute}) {
            const SpirvResult m = EmitSpirv(p, stage);
            const std::string why = m.error.empty() ? CheckSpirvStructure(m.words) : m.error;
            CHECK(why.empty(), "graph %d as SPIR-V: %s", t, why.c_str());
            if (argc > 1 && t < 600) {
                std::ofstream f(std::string(argv[1]) + "/" + std::to_string(t) + ".spv", std::ios::binary);
                f.write(reinterpret_cast<const char*>(m.words.data()), static_cast<std::streamsize>(m.words.size() * 4));
                ++written;
            }
        }
    }
    std::printf("structure: %d graphs with a shape, %d with a table, %d checks, %d failures\n", shaped, tabled, g_checks, g_fails);
    return g_fails ? 1 : 0;
}
