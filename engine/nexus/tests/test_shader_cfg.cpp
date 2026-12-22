// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS shader control flow: programs assembled with tests/shader_asm.h (encodings checked
// against envydis) are split into blocks; the reconvergence stack (SSY/SYNC, PBK/BRK) must be
// resolved to plain jumps, and everything the analysis cannot resolve must be refused by name.
#include <cstdio>
#include <string>

#include "gpu/shader/cfg.h"
#include "shader_asm.h"

using namespace nexus::gpu::shader;
using shader_asm::Asm;
using nexus::u32;
using nexus::u64;

static int checks, failures;
#define CHECK(c, ...) do { ++checks; if (!(c)) { ++failures; std::printf("FAIL " __VA_ARGS__); std::printf("\n"); } } while (0)

static Cfg Build(Asm& a) {
    const auto w = a.Finish();
    return BuildCfg([w](u32 o, nexus::u64& v) { if (o / 8 >= w.size()) return false; v = w[o / 8]; return true; }, 8, static_cast<u32>(w.size() * 8));
}
static const Block* At(const Cfg& c, u32 o) { const int k = c.Find(o); return k < 0 ? nullptr : &c.blocks[k]; }

int main() {
    { // straight line across a scheduling word
        Asm a;
        for (int k = 0; k < 5; ++k) a.Mov32i(k, k);
        a.Exit();
        const Cfg c = Build(a);
        CHECK(c.error.empty() && c.blocks.size() == 1, "straight: %s %zu", c.error.c_str(), c.blocks.size());
        CHECK(c.blocks.size() == 1 && c.blocks[0].insns.size() == 6 && c.blocks[0].insns[3] == 0x28 && c.blocks[0].end_kind == Block::End::Exit,
              "straight insns skip 0x20");
    }
    { // if / else reconverging through SSY and SYNC
        Asm a;
        a.Ssy("join");
        const u32 bra = a.Bra("else", 0);
        const u32 then_ = a.Mov32i(1, 1);
        a.Sync();
        a.Label("else");
        a.Mov32i(1, 2);
        a.Sync();
        a.Label("join");
        a.Exit();
        const u32 join = a.labels["join"], els = a.labels["else"];
        const Cfg c = Build(a);
        CHECK(c.error.empty() && c.blocks.size() == 4, "if/else: %s %zu", c.error.c_str(), c.blocks.size());
        const Block* e = At(c, 8);
        CHECK(e && e->end_kind == Block::End::CondJump && e->target == els && e->fallthrough == then_ && e->pred == 0 && e->insns.back() == bra, "entry ends with @P0 BRA");
        CHECK(e && e->stack.empty() && e->stack_out_taken.size() == 1 && e->stack_out_taken[0].target == join, "SSY pushed before the branch");
        const Block* t = At(c, then_);
        CHECK(t && t->end_kind == Block::End::Jump && t->target == join && t->stack_out_taken.empty() && t->stack.size() == 1, "then: SYNC jumps to the SSY target and pops");
        const Block* el = At(c, els);
        CHECK(el && el->end_kind == Block::End::Jump && el->target == join, "else: SYNC to join");
        const Block* j = At(c, join);
        CHECK(j && j->stack.empty() && j->end_kind == Block::End::Exit, "join with an empty stack");
    }
    { // loop with PBK / BRK and a back edge
        Asm a;
        a.Pbk("out");
        a.Label("loop");
        a.Mov32i(0, 1);
        a.Brk(1);
        a.Bra("loop");
        a.Label("out");
        a.Exit();
        const u32 loop = a.labels["loop"], out = a.labels["out"];
        const Cfg c = Build(a);
        CHECK(c.error.empty(), "loop: %s", c.error.c_str());
        const Block* l = At(c, loop);
        CHECK(l && l->stack.size() == 1 && l->stack[0].kind == StackEntry::Pbk && l->end_kind == Block::End::CondJump && l->target == out && l->pred == 1,
              "loop head: @P1 BRK to the PBK target");
        const Block* back = l ? At(c, l->fallthrough) : nullptr;
        CHECK(back && back->end_kind == Block::End::Jump && back->target == loop, "back edge");
        const Block* o = At(c, out);
        CHECK(o && o->stack.empty(), "loop exit pops the PBK");
    }
    { // BRK pops SSY entries above the PBK
        Asm a;
        a.Pbk("out");
        a.Ssy("j");
        a.Brk(2);
        a.Sync();
        a.Label("j");
        a.Exit();
        a.Label("out");
        a.Exit();
        const Cfg c = Build(a);
        const Block* o = At(c, a.labels["out"]);
        CHECK(c.error.empty() && o && o->stack.empty(), "BRK through an SSY: %s", c.error.c_str());
    }
    { // @!PT never executes; conditional EXIT and KIL continue
        Asm a;
        a.Bra("x", shader_asm::PT, true);
        a.Exit(3);
        a.Kil(4, true);
        a.Exit();
        a.Label("x");
        a.Exit();
        const Cfg c = Build(a);
        CHECK(c.error.empty() && c.Find(a.labels["x"]) < 0, "@!PT BRA ignored: %s", c.error.c_str());
        CHECK(c.blocks.size() == 3 && c.blocks[0].end_kind == Block::End::CondExit && c.blocks[1].end_kind == Block::End::CondKill && c.blocks[1].pred_not,
              "conditional exit and kill");
    }
    // refusals
    auto refused = [](Asm& a, const char* what) { const Cfg c = Build(a); const bool ok = c.error.find(what) != std::string::npos; if (!ok) std::printf("  got: '%s'\n", c.error.c_str()); return ok; };
    { Asm a; a.Emit(0xcd613e30d8f16adfull); a.Exit(); CHECK(refused(a, "unknown instruction"), "unknown word"); }
    { Asm a; a.Sync(); a.Exit(); CHECK(refused(a, "without a matching SSY"), "SYNC without SSY"); }
    { Asm a; a.Brk(); a.Exit(); CHECK(refused(a, "without a matching PBK"), "BRK without PBK"); }
    { Asm a; a.Pbk("e"); a.Sync(); a.Label("e"); a.Exit(); CHECK(refused(a, "without a matching SSY"), "SYNC with PBK on top"); }
    { Asm a; a.Brx(1); a.Exit(); CHECK(refused(a, "BRX"), "indirect branch"); }
    { Asm a; a.Mov32i(0, 0); a.Mov32i(1, 1); CHECK(refused(a, "runs past its end"), "no EXIT"); }
    { // a sched-word target
        Asm a; const u32 o = a.Bra("x"); a.Label("x"); a.Exit();
        auto w = a.Finish();
        w[o / 8] = (w[o / 8] & ~(0xFFFFFFull << 20)) | (static_cast<nexus::u64>(0x20 - (o + 8)) << 20);
        const Cfg c = BuildCfg([w](u32 off, nexus::u64& v) { if (off / 8 >= w.size()) return false; v = w[off / 8]; return true; }, 8, static_cast<u32>(w.size() * 8));
        CHECK(c.error.find("not an instruction") != std::string::npos, "branch to a scheduling word: %s", c.error.c_str());
    }
    { // the same instruction reached with two stacks
        Asm a;
        a.Bra("x", 0);
        a.Ssy("y");
        a.Label("x");
        a.Exit();
        a.Label("y");
        a.Exit();
        const Cfg c = Build(a);
        const u32 x = a.labels["x"];
        bool copied = false; // the second copy continues the block after SSY
        for (const Block& b : c.blocks) for (u32 o : b.insns) copied |= o == x + kCopy;
        CHECK(c.error.empty() && c.Find(x) >= 0 && copied, "one copy for each stack: %s", c.error.c_str());
    }
    std::printf("shader cfg: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
