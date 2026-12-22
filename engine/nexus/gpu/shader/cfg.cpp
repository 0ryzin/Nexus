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
    u32 next = 0; // the instruction after it
    u8 pred = 7, cc = 0xF;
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
    // Where a code offset reached with this stack is (its copy: see cfg.h).
    u32 Place(u32 offset, const std::vector<StackEntry>& s) {
        auto& copies = copies_[offset];
        for (const auto& [stack, at] : copies) if (stack == s) return at;
        if (copies.size() >= kMaxCopies) {
            Fail(offset, "code at " + Hex(offset) + " is reached with more than " + std::to_string(kMaxCopies) + " reconvergence stacks (recursion?)");
            return offset;
        }
        const u32 at = offset + static_cast<u32>(copies.size()) * kCopy;
        copies.push_back({s, at});
        return at;
    }
    u32 Push(u32 offset, std::vector<StackEntry> s) { // a block starts there; its place
        const u32 at = Place(offset, s);
        leaders.insert(at);
        work_.push_back({at, std::move(s)});
        return at;
    }
    void Run(u32 entry) {
        Push(entry, {});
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

    std::map<u32, std::vector<std::pair<std::vector<StackEntry>, u32>>> copies_;

    static bool CcAlways(const Insn& i) { return i.Bits(0, 5) == 0xF; }

    void Walk(u32 o, std::vector<StackEntry> s) {
        for (;;) {
            if (info.count(o)) return; // been here (with this stack: each has its own copy)
            const u32 at = CodeOffset(o);
            u64 w;
            if (at >= max_ || !read_(at, w)) { Fail(at, "the program runs past its end at " + Hex(at)); return; }
            const Insn i = Decode(w);
            if (i.op == Op::Invalid) { Fail(at, "unknown instruction " + Hex(w) + " at " + Hex(at)); return; }
            Info& in = info[o];
            in.stack = s;
            const bool never = i.pred == 7 && i.pred_not;
            const bool cond = i.pred != 7 || !CcAlways(i); // (looked at for control instructions only)
            const u32 next = NextInsn(at);
            auto go_on = [&] { o = in.next = Place(next, s); };
            auto end = [&](Block::End e, u32 target, std::vector<StackEntry> taken) {
                in.terminator = true;
                in.end = e;
                in.pred = i.pred;
                in.pred_not = i.pred_not;
                in.cc = static_cast<u8>(i.Bits(0, 5));
                in.out_taken = taken;
                in.out_next = s;
                if (e == Block::End::Jump || e == Block::End::CondJump) in.target = Push(target, std::move(taken));
                if (e == Block::End::CondJump || e == Block::End::CondExit || e == Block::End::CondKill) in.next = Push(next, s);
                else in.next = next;
            };
            if (never) { go_on(); continue; } // @!PT: never executes
            switch (i.op) {
            case Op::SSY: case Op::PBK: case Op::PCNT: {
                if (i.form == Form::Cbuf) { Fail(at, std::string(OpName(i.op)) + " with a constant-buffer target at " + Hex(at) + " is not supported"); return; }
                i64 t = static_cast<i64>(at) + 8 + i.branch;
                if (!ValidTarget(at, t)) return;
                s.push_back({i.op == Op::SSY ? StackEntry::Ssy : i.op == Op::PBK ? StackEntry::Pbk : StackEntry::Pcnt, static_cast<u32>(t)});
                go_on();
                continue;
            }
            case Op::BRA: {
                if (i.form == Form::Cbuf) { Fail(at, "BRA with a constant-buffer target at " + Hex(at) + " is not supported"); return; }
                i64 t = static_cast<i64>(at) + 8 + i.branch;
                if (!ValidTarget(at, t)) return;
                end(cond ? Block::End::CondJump : Block::End::Jump, static_cast<u32>(t), s);
                return;
            }
            case Op::SYNC: case Op::BRK: case Op::CONT: {
                std::vector<StackEntry> t = s;
                if (i.op == Op::SYNC) {
                    if (t.empty() || t.back().kind != StackEntry::Ssy) { Fail(at, "SYNC at " + Hex(at) + " without a matching SSY"); return; }
                } else {
                    const auto want = i.op == Op::BRK ? StackEntry::Pbk : StackEntry::Pcnt;
                    while (!t.empty() && t.back().kind != want) t.pop_back();
                    if (t.empty()) { Fail(at, std::string(OpName(i.op)) + " at " + Hex(at) + (i.op == Op::BRK ? " without a matching PBK" : " without a matching PCNT")); return; }
                }
                const u32 target = t.back().target;
                t.pop_back();
                end(cond ? Block::End::CondJump : Block::End::Jump, target, std::move(t));
                return;
            }
            case Op::EXIT: case Op::KIL: {
                const bool kil = i.op == Op::KIL;
                end(cond ? (kil ? Block::End::CondKill : Block::End::CondExit) : (kil ? Block::End::Kill : Block::End::Exit), 0, s);
                return;
            }
            case Op::PRET: case Op::CAL: { // PRET pushes a return address; CAL pushes the next instruction and jumps
                if (i.form == Form::Cbuf) { Fail(at, std::string(OpName(i.op)) + " with a constant-buffer target at " + Hex(at) + " is not supported"); return; }
                i64 t = static_cast<i64>(at) + 8 + i.branch;
                if (!ValidTarget(at, t)) return;
                if (i.op == Op::PRET) {
                    s.push_back({StackEntry::Call, static_cast<u32>(t)});
                    go_on();
                    continue;
                }
                std::vector<StackEntry> inner = s;
                inner.push_back({StackEntry::Call, next});
                end(Block::End::Jump, static_cast<u32>(t), std::move(inner)); // (no predicate or condition-code field)
                return;
            }
            case Op::RET: {
                std::vector<StackEntry> t = s;
                while (!t.empty() && t.back().kind != StackEntry::Call) t.pop_back();
                if (t.empty()) { Fail(at, "RET at " + Hex(at) + " outside a function"); return; }
                const u32 target = t.back().target;
                t.pop_back();
                end(cond ? Block::End::CondJump : Block::End::Jump, target, std::move(t));
                return;
            }
            case Op::BRX: case Op::JMX: case Op::JMP: case Op::JCAL:
            case Op::PLONGJMP: case Op::LONGJMP: case Op::PEXIT: case Op::BPT: case Op::RAM: case Op::SAM:
            case Op::RTT: case Op::IDE: case Op::SETCRSPTR: case Op::GETCRSPTR:
                Fail(at, std::string(OpName(i.op)) + " at " + Hex(at) + " is not supported by the control-flow analysis yet");
                return;
            default:
                go_on();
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
            const u32 next = in.next;
            if (in.terminator) {
                b.end_kind = in.end;
                b.target = in.target;
                b.fallthrough = next;
                b.pred = in.pred;
                b.pred_not = in.pred_not;
                b.cc = in.cc;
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
