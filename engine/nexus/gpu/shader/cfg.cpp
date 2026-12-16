// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Maxwell shader control flow (see cfg.h). Original NEXUS code.
#include "gpu/shader/cfg.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>
#include <utility>

namespace nexus::gpu::shader {

int Cfg::Find(u32 offset) const {
    auto it = std::lower_bound(blocks.begin(), blocks.end(), offset, [](const Block& b, u32 o) { return b.begin < o; });
    return it != blocks.end() && it->begin == offset ? static_cast<int>(it - blocks.begin()) : -1;
}

namespace {

std::string Hex(u64 v) { char b[24]; std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v)); return b; }

struct Info {
    std::vector<StackEntry> stack;
    bool terminator = false;
    Block::End end = Block::End::Fallthrough;
    u32 target = 0;
    u8 pred = 7;
    bool pred_not = false;
    std::vector<StackEntry> out_taken, out_next;
};

class Walker {
public:
    Walker(const CodeReader& r, u32 max) : read_(r), max_(max) {}
    std::map<u32, Info> info;
    std::set<u32> leaders;
    std::string error;
    u32 error_offset = 0;

    bool Fail(u32 o, std::string what) {
        if (error.empty()) { error = std::move(what); error_offset = o; }
        return false;
    }
    // A target on a group's scheduling word means the group's first instruction (nouveau's
    // generated code branches there when a block starts a group; seen in UAM-compiled loops).
    bool ValidTarget(u32 from, i64& t) {
        if (t >= 0 && t % 32 == 0) t += 8;
        if (t < 0 || t >= max_ || t % 8 != 0 || (t / 8) % 4 == 0)
            return Fail(from, "branch at " + Hex(from) + " to " + Hex(static_cast<u64>(t)) + ", which is not an instruction of the program");
        return true;
    }
    void Push(u32 o, std::vector<StackEntry> s, bool leader) {
        if (leader) leaders.insert(o);
        work_.push_back({o, std::move(s)});
    }
    void Run(u32 entry) {
        Push(entry, {}, true);
        while (!work_.empty() && error.empty()) {
            auto [o, s] = std::move(work_.back());
            work_.pop_back();
            Walk(o, std::move(s));
        }
    }

private:
    const CodeReader& read_;
    u32 max_;
    std::vector<std::pair<u32, std::vector<StackEntry>>> work_;

    static bool CcAlways(const Insn& i) { return i.Bits(0, 5) == 0xF; }

    void Walk(u32 o, std::vector<StackEntry> s) {
        for (;;) {
            if (auto it = info.find(o); it != info.end()) {
                if (it->second.stack != s)
                    Fail(o, "instruction at " + Hex(o) + " is reached with two different reconvergence stacks");
                return;
            }
            u64 w;
            if (o >= max_ || !read_(o, w)) { Fail(o, "the program runs past its end at " + Hex(o)); return; }
            const Insn i = Decode(w);
            if (i.op == Op::Invalid) { Fail(o, "unknown instruction " + Hex(w) + " at " + Hex(o)); return; }
            Info& in = info[o];
            in.stack = s;
            const bool never = i.pred == 7 && i.pred_not;
            const bool cond = i.pred != 7;
            const u32 next = NextInsn(o);
            auto end = [&](Block::End e, u32 target, std::vector<StackEntry> taken) {
                in.terminator = true;
                in.end = e;
                in.target = target;
                in.pred = i.pred;
                in.pred_not = i.pred_not;
                in.out_taken = taken;
                in.out_next = s;
                if (e == Block::End::Jump || e == Block::End::CondJump) Push(target, std::move(taken), true);
                if (e == Block::End::CondJump || e == Block::End::CondExit || e == Block::End::CondKill) Push(next, s, true);
            };
            if (never) { o = next; continue; } // @!PT: never executes
            switch (i.op) {
            case Op::SSY: case Op::PBK: case Op::PCNT: {
                if (i.form == Form::Cbuf) { Fail(o, std::string(OpName(i.op)) + " with a constant-buffer target at " + Hex(o) + " is not supported"); return; }
                i64 t = static_cast<i64>(o) + 8 + i.branch;
                if (!ValidTarget(o, t)) return;
                s.push_back({i.op == Op::SSY ? StackEntry::Ssy : i.op == Op::PBK ? StackEntry::Pbk : StackEntry::Pcnt, static_cast<u32>(t)});
                o = next;
                continue;
            }
            case Op::BRA: {
                if (i.form == Form::Cbuf) { Fail(o, "BRA with a constant-buffer target at " + Hex(o) + " is not supported"); return; }
                if (!CcAlways(i)) { Fail(o, "BRA with a condition-code test at " + Hex(o) + " is not supported"); return; }
                i64 t = static_cast<i64>(o) + 8 + i.branch;
                if (!ValidTarget(o, t)) return;
                end(cond ? Block::End::CondJump : Block::End::Jump, static_cast<u32>(t), s);
                return;
            }
            case Op::SYNC: case Op::BRK: case Op::CONT: {
                if (!CcAlways(i)) { Fail(o, std::string(OpName(i.op)) + " with a condition-code test at " + Hex(o) + " is not supported"); return; }
                std::vector<StackEntry> t = s;
                if (i.op == Op::SYNC) {
                    if (t.empty() || t.back().kind != StackEntry::Ssy) { Fail(o, "SYNC at " + Hex(o) + " without a matching SSY"); return; }
                } else {
                    const auto want = i.op == Op::BRK ? StackEntry::Pbk : StackEntry::Pcnt;
                    while (!t.empty() && t.back().kind != want) t.pop_back();
                    if (t.empty()) { Fail(o, std::string(OpName(i.op)) + " at " + Hex(o) + (i.op == Op::BRK ? " without a matching PBK" : " without a matching PCNT")); return; }
                }
                const u32 target = t.back().target;
                t.pop_back();
                end(cond ? Block::End::CondJump : Block::End::Jump, target, std::move(t));
                return;
            }
            case Op::EXIT: case Op::KIL: {
                if (!CcAlways(i)) { Fail(o, std::string(OpName(i.op)) + " with a condition-code test at " + Hex(o) + " is not supported"); return; }
                const bool kil = i.op == Op::KIL;
                end(cond ? (kil ? Block::End::CondKill : Block::End::CondExit) : (kil ? Block::End::Kill : Block::End::Exit), 0, s);
                return;
            }
            case Op::BRX: case Op::JMX: case Op::JMP: case Op::CAL: case Op::JCAL: case Op::RET: case Op::PRET:
            case Op::PLONGJMP: case Op::LONGJMP: case Op::PEXIT: case Op::BPT: case Op::RAM: case Op::SAM:
            case Op::RTT: case Op::IDE: case Op::SETCRSPTR: case Op::GETCRSPTR:
                Fail(o, std::string(OpName(i.op)) + " at " + Hex(o) + " is not supported by the control-flow analysis yet");
                return;
            default:
                o = next;
                continue;
            }
        }
    }
};

} // namespace

Cfg BuildCfg(const CodeReader& read, u32 entry, u32 max_bytes) {
    Cfg cfg;
    Walker w(read, max_bytes);
    if (entry % 8 != 0 || (entry / 8) % 4 == 0) { cfg.error = "entry " + Hex(entry) + " is not an instruction"; cfg.error_offset = entry; return cfg; }
    w.Run(entry);
    if (!w.error.empty()) { cfg.error = w.error; cfg.error_offset = w.error_offset; return cfg; }
    cfg.instruction_count = static_cast<u32>(w.info.size());
    for (u32 leader : w.leaders) {
        Block b;
        b.begin = leader;
        b.stack = w.info.at(leader).stack;
        for (u32 o = leader;;) {
            const Info& in = w.info.at(o);
            b.insns.push_back(o);
            b.end = o + 8;
            const u32 next = NextInsn(o);
            if (in.terminator) {
                b.end_kind = in.end;
                b.target = in.target;
                b.fallthrough = next;
                b.pred = in.pred;
                b.pred_not = in.pred_not;
                b.stack_out_taken = in.out_taken;
                b.stack_out_next = in.out_next;
                break;
            }
            if (w.leaders.count(next)) {
                b.end_kind = Block::End::Fallthrough;
                b.fallthrough = next;
                // the stack after this instruction (it may have pushed) is the next block's entry stack
                b.stack_out_next = w.info.at(next).stack;
                break;
            }
            o = next;
        }
        cfg.blocks.push_back(std::move(b));
    }
    std::sort(cfg.blocks.begin(), cfg.blocks.end(), [](const Block& a, const Block& b) { return a.begin < b.begin; });
    return cfg;
}

} // namespace nexus::gpu::shader
