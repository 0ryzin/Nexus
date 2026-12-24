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
    std::vector<std::pair<u32, u32>> cases;
    bool has_next = false;
    u32 next = 0; // the instruction after it
    u8 pred = 7, cc = 0xF;
    bool pred_not = false;
    std::vector<StackEntry> out_taken, out_next;
};

class Walker {
public:
    Walker(const CodeReader& r, u32 max, const ConstantReader& constants) : read_(r), max_(max), constants_(constants) {}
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
    const ConstantReader& constants_;
    std::vector<std::pair<u32, std::vector<StackEntry>>> work_;

    std::map<u32, std::vector<std::pair<std::vector<StackEntry>, u32>>> copies_;

    // The instruction before `at` that writes register r, searched backwards through the code (a compiler
    // puts a jump table's code in one place). Anything else that could write it gives an instruction that
    // the caller does not expect, which it refuses.
    bool Writer(u32 at, u32 r, Insn& out, u32& where) const {
        for (int n = 0; n < 64 && at > 8; ++n) {
            at -= 8;
            if (at / 8 % 4 == 0) at -= 8;
            u64 w;
            if (!read_(at, w)) return false;
            const Insn i = Decode(w);
            switch (i.op) { // (their low bits are no destination)
            case Op::NOP: case Op::BRA: case Op::SSY: case Op::SYNC: case Op::PBK: case Op::BRK: case Op::PCNT: case Op::CONT: case Op::STG: case Op::STL: case Op::STS:
            case Op::AST: case Op::ISETP: case Op::FSETP: case Op::PSETP: case Op::EXIT: case Op::KIL: case Op::MEMBAR: case Op::SUST: continue;
            default: break;
            }
            if (i.Bits(0, 8) == r) { out = i; where = at; return true; }
        }
        return false;
    }
    // BRX through a table: LDC Rt = c[slot][Ri + offset]; BRX Rt, with Ri = Rx << 2 and Rx clamped by an
    // IMNMX, or compared with its limit by an ISETP before. The entries are read from the constant buffer.
    bool JumpTable(u32 at, const Insn& brx, std::vector<std::pair<u32, i64>>& entries) {
        auto no = [&](const char* why) { return Fail(at, "BRX at " + Hex(at) + ": " + why); };
        Insn ldc, shl;
        u32 where = 0;
        if (brx.Bit(5)) return no("a target from a constant buffer");
        if (!Writer(at, brx.Bits(8, 8), ldc, where) || ldc.op != Op::LDC || ldc.Bits(48, 3) != 4 || ldc.Bits(44, 2)) return no("its target is not read from a jump table (LDC)");
        const u32 slot = ldc.Bits(36, 5), base = static_cast<u32>(static_cast<i32>(ldc.Bits(20, 16) << 16) >> 16), index = ldc.Bits(8, 8);
        if (index == 255) return no("a jump table without an index");
        if (!Writer(where, index, shl, where) || shl.op != Op::SHL || shl.form != Form::Imm || shl.imm != 2) return no("a jump table index that is not a register times 4");
        u32 last = 0, at2 = where;
        bool bound = false;
        Insn mm;
        std::set<u32> xs = {shl.Bits(8, 8)}; // the index, and the register it was copied from
        for (u32 x = shl.Bits(8, 8), n = 0; n < 4 && Writer(at2, x, mm, at2); ++n) {
            if (mm.op == Op::IMNMX && mm.form == Form::Imm && mm.Bits(39, 3) == 7 && !mm.Bit(42)) { last = mm.imm; bound = true; }
            if (mm.op != Op::MOV || mm.form != Form::Reg) break;
            xs.insert(x = mm.rb);
        }
        for (u32 o = where, n = 0; !bound && n < 64 && o > 8; ++n) { // a comparison of the index with a constant
            o -= 8;
            if (o / 8 % 4 == 0) o -= 8;
            u64 w;
            if (!read_(o, w)) break;
            const Insn i = Decode(w);
            if (i.op == Op::ISETP && i.form == Form::Imm && xs.count(i.Bits(8, 8))) { last = i.imm; bound = true; }
        }
        if (!bound) return no("a jump table whose length is not known (no limit on its index)");
        if (last > 1023) return no("a jump table of more than 1024 entries");
        for (u32 k = 0; k <= last; ++k) {
            u32 v;
            if (!constants_ || !constants_(slot, base + 4 * k, v)) {
                if (k && constants_) break; // the comparison's limit may be one past the table
                return no("its jump table is in a constant buffer that cannot be read");
            }
            entries.push_back({v, i64{at} + 8 + brx.branch + static_cast<i32>(v)});
        }
        return true;
    }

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
            case Op::BRX: {
                std::vector<std::pair<u32, i64>> entries;
                if (!JumpTable(at, i, entries)) return;
                in.terminator = true;
                in.end = Block::End::Switch;
                in.pred = i.pred;
                in.pred_not = i.pred_not;
                in.cc = static_cast<u8>(i.Bits(0, 5));
                in.out_taken = in.out_next = s;
                std::vector<std::pair<u32, u32>> cases;
                std::set<u32> seen;
                for (auto [value, t] : entries) {
                    if (!seen.insert(value).second) continue;
                    if (t >= 0 && t % 32 == 0) t += 8;
                    if (t < 0 || t >= max_ || t % 8 != 0 || (t / 8) % 4 == 0) continue; // not an instruction: no thread can go there
                    cases.push_back({value, Push(static_cast<u32>(t), s)});
                }
                const u32 after = cond ? Push(next, s) : next;
                Info& in2 = info[o];
                in2.cases = std::move(cases);
                in2.has_next = cond;
                in2.next = after;
                return;
            }
            case Op::JMX: case Op::JMP: case Op::JCAL:
            case Op::PLONGJMP: case Op::LONGJMP: case Op::PEXIT: case Op::BPT:
            case Op::RTT: case Op::IDE: case Op::SETCRSPTR: case Op::GETCRSPTR:
                Fail(at, std::string(OpName(i.op)) + " at " + Hex(at) + " is not supported by the control-flow analysis yet");
                return;
            // (SAM, RAM: which threads run is kept and restored, which a program for one thread does not see)
            default:
                go_on();
                continue;
            }
        }
    }
};

} // namespace

Cfg BuildCfg(const CodeReader& read, u32 entry, u32 max_bytes, const ConstantReader& constants) {
    Cfg cfg;
    Walker w(read, max_bytes, constants);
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
                b.cases = in.cases;
                b.has_fallthrough = in.has_next;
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
