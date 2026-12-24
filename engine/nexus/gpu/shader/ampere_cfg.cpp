// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS Ampere shader control flow (ampere.h). Original NEXUS code.
//
// Threads of a warp that part ways meet again through barriers (BSSY, BSYNC, BREAK): for one thread BSYNC is a wait
// and goes on after it, so none of these is a jump. Functions are called with CALL.REL after a MOV of the return
// address into a register; RET.REL jumps to a register. Calls are resolved here: each caller has its own copy of the
// function (cfg.h), and RET goes back to the caller.
#include "gpu/shader/ampere.h"

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>

namespace nexus::gpu::shader {

bool AmpereUniform(u32 op) {
    const u32 low = op & 0x1FF;
    return (low >= 0x80 && low <= 0xBF) || op == 0x9C3;
}

namespace {

std::string Hex(u64 v) { char b[24]; std::snprintf(b, sizeof b, "0x%llx", static_cast<unsigned long long>(v)); return b; }

struct Info {
    std::vector<StackEntry> stack;
    bool terminator = false;
    Block::End end = Block::End::Fallthrough;
    u32 target = 0, next = 0;
    bool has_next = false;
    std::vector<std::pair<u32, u32>> cases;
};

class Walker {
public:
    Walker(const CodeReader& r, u32 max, const ConstantReader& c) : read_(r), max_(max), constants_(c) {}
    std::map<u32, Info> info;
    std::set<u32> leaders;
    std::string error;
    u32 error_offset = 0;

    void Run() {
        Push(0, {});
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

    bool Fail(u32 o, std::string what) { if (error.empty()) { error = std::move(what); error_offset = o; } return false; }
    u32 Place(u32 offset, const std::vector<StackEntry>& s) {
        auto& copies = copies_[offset];
        for (const auto& [stack, at] : copies) if (stack == s) return at;
        if (copies.size() >= kMaxCopies) { Fail(offset, "code at " + Hex(offset) + " is reached with too many call stacks (recursion?)"); return offset; }
        const u32 at = offset + static_cast<u32>(copies.size()) * kCopy;
        copies.push_back({s, at});
        return at;
    }
    u32 Push(u32 offset, std::vector<StackEntry> s) {
        const u32 at = Place(offset, s);
        leaders.insert(at);
        work_.push_back({at, std::move(s)});
        return at;
    }
    bool Target(u32 from, i64 t) { return (t >= 0 && t < max_ && t % 16 == 0) || Fail(from, "branch at " + Hex(from) + " to " + Hex(static_cast<u64>(t)) + ", which is not an instruction of the program"); }

    static bool WritesRegister(u32 op) { // bits 23:16 name a register that is written
        switch (op & 0x1FF) {
        case 0x0B: case 0x0C: case 0x0D: case 0x1C: case 0x2A: case 0x34: case 0x04: // comparisons, predicates
        case 0x186: case 0x187: case 0x188: case 0x122: case 0x18E: case 0x1A6: case 0x1A0: case 0x19F: case 0x19B: case 0x19C: case 0x19D: case 0x19E: // stores
        case 0x118: case 0x11A: case 0x11D: case 0x192: case 0x18F: case 0x127: return false;
        default: return !((op & 0x1FF) >= 0x140 && (op & 0x1FF) <= 0x15F && op != 0x355 && op != 0x34E);
        }
    }
    // The instruction before `at` that writes a register, looked for backwards through the code.
    bool Writer(u32 at, u32 r, bool uniform, AmpereInsn& out, u32& where) const {
        for (int n = 0; n < 256 && at >= 16; ++n) {
            at -= 16;
            AmpereInsn i;
            if (!ReadAmpere(read_, at, i)) return false;
            const bool u = AmpereUniform(i.Op()) || i.Op() == 0x3C2 || i.Op() == 0x3C4;
            if (u == uniform && WritesRegister(i.Op()) && i.Bits(16, uniform ? 6 : 8) == r) { out = i; where = at; return true; }
        }
        return false;
    }
    // A register that is a copy of another: MOV, IMAD.MOV, UMOV, MOV Rd, URs, R2UR.
    static bool Copies(const AmpereInsn& i, u32& r, bool& uniform) {
        switch (i.Op()) {
        case 0x202: r = i.Bits(32, 8); uniform = false; return true;
        case 0xC02: case 0xC82: r = i.Bits(32, 6); uniform = true; return true;
        case 0x3C2: r = i.Bits(24, 8); uniform = false; return true;
        case 0x224: if (i.Bits(24, 8) == 255 && !i.Bit(75)) { r = i.Bits(64, 8); uniform = false; return true; } return false;
        case 0x210: if (i.Bits(24, 8) == 255 && i.Bits(32, 8) == 255 && !i.Bit(74) && !i.Bit(75)) { r = i.Bits(64, 8); uniform = false; return true; } return false;
        default: return false;
        }
    }
    // BRX through a table: its register holds a word of a constant buffer, c[slot][index * 4 + offset], and the
    // index was limited (IMNMX) or compared (ISETP) before.
    bool JumpTable(u32 at, const AmpereInsn& brx, i64 base, std::vector<std::pair<u32, i64>>& entries) {
        const auto no = [&](const char* why) { return Fail(at, "BRX at " + Hex(at) + ": " + why); };
        AmpereInsn load, shift;
        u32 where = at, r;
        bool u = brx.Op() == 0x958;
        r = brx.Bits(24, u ? 6 : 8);
        for (int n = 0;; ++n) {
            if (n > 8 || !Writer(where, r, u, load, where)) return no("its target is not read from a jump table");
            if (!Copies(load, r, u)) break;
        }
        if ((load.Op() != 0xB82 && load.Op() != 0xABB && load.Op() != 0xAB9) || load.Bits(73, 3) < 4) return no("its target is not read from a jump table");
        const u32 slot = load.Bits(54, 5), offset = load.Bits(38, 16);
        if (load.Op() == 0xAB9 && load.Bit(91)) return no("a jump table in a buffer given by a descriptor");
        r = load.Bits(24, u ? 6 : 8);
        if (load.Op() == 0xAB9 || r == (u ? 63u : 255u)) return no("a jump table without an index");
        for (int n = 0;; ++n) {
            if (n > 8 || !Writer(where, r, u, shift, where)) return no("a jump table index that is not a register times 4");
            if (!Copies(shift, r, u)) break;
        }
        const u32 op = shift.Op();
        const bool times4 = ((op == 0x819 || op == 0x899) && shift.Bits(32, 32) == 2 && !shift.Bit(76)) || ((op == 0x824 || op == 0x8A4) && shift.Bits(32, 32) == 4 && shift.Bits(64, 8) == (op == 0x8A4 ? 63u : 255u));
        if (!times4) return no("a jump table index that is not a register times 4");
        std::set<std::pair<u32, bool>> xs{{shift.Bits(24, u ? 6 : 8), u}};
        u32 last = 0;
        bool bound = false;
        for (u32 o = where, n = 0; !bound && n < 256 && o >= 16; ++n) {
            o -= 16;
            AmpereInsn i;
            if (!ReadAmpere(read_, o, i)) break;
            const bool iu = AmpereUniform(i.Op()) || i.Op() == 0x3C2;
            const std::pair<u32, bool> d{i.Bits(16, iu ? 6 : 8), iu}, a{i.Bits(24, iu ? 6 : 8), iu};
            const u32 low = i.Op() & 0x1FF;
            if (i.Bits(9, 3) == 4 && (low == 0x0C || low == 0x8C) && xs.count(a)) { last = i.Bits(32, 32); bound = true; }
            if (!WritesRegister(i.Op()) || !xs.count(d)) continue;
            if (i.Bits(9, 3) == 4 && (low == 0x17 || low == 0x85) && i.Bits(87, 4) == 7) { last = i.Bits(32, 32); bound = true; break; }
            u32 from; bool fu;
            if (Copies(i, from, fu)) xs.insert({from, fu});
        }
        if (!bound) return no("a jump table whose length is not known (no limit on its index)");
        if (last > 1023) return no("a jump table of more than 1024 entries");
        for (u32 k = 0; k <= last; ++k) {
            u32 v;
            if (!constants_ || !constants_(slot, offset + 4 * k, v)) {
                if (k && constants_) break;
                return no("its jump table is in a constant buffer that cannot be read");
            }
            entries.push_back({v, base + static_cast<i32>(v)});
        }
        return true;
    }
    // The return address of a call: the last constant that was moved into a register and is an instruction after a call.
    u32 ReturnAddress(u32 at) const {
        for (u32 o = at, n = 0; n < 64 && o >= 16; ++n) {
            o -= 16;
            AmpereInsn i;
            if (!ReadAmpere(read_, o, i)) break;
            if ((i.Op() == 0x802 || (i.Op() == 0x424 && i.Bits(24, 8) == 255)) && i.Bits(32, 32) == at + 16) return at + 16;
            if (i.Op() == 0x944 || i.Op() == 0x947 || i.Op() == 0x950) break;
        }
        return 0;
    }

    void Walk(u32 o, std::vector<StackEntry> s) {
        for (;;) {
            if (info.count(o)) return;
            const u32 at = CodeOffset(o);
            AmpereInsn i;
            if (at + 16 > max_ || !ReadAmpere(read_, at, i)) { Fail(at, "the program runs past its end at " + Hex(at)); return; }
            Info& in = info[o];
            in.stack = s;
            const u32 op = i.Op(), next = at + 16;
            const bool never = i.Bits(12, 4) == 15 || ((op == 0x947 || op == 0x94D || op == 0x95B) && i.Bits(87, 4) == 15);
            const bool cond = i.Bits(12, 4) != 7 || (op != 0x944 && op != 0x950 && i.Bits(87, 4) != 7) || (op == 0x547 && i.Bits(24, 4) != 7);
            const auto go_on = [&] { o = in.next = Place(next, s); };
            const auto end = [&](Block::End e, u32 target, std::vector<StackEntry> taken) {
                in.terminator = true;
                in.end = e;
                if (e == Block::End::Jump || e == Block::End::CondJump) in.target = Push(target, std::move(taken));
                if (e == Block::End::CondJump || e == Block::End::CondExit || e == Block::End::CondKill) in.next = Push(next, s);
                else in.next = next;
            };
            if (never) { go_on(); continue; }
            switch (op) {
            case 0x947: case 0x547: case 0x944: { // BRA; CALL.REL
                const i64 t = i64{next} + i.Distance();
                if (op != 0x944 && i.Bits(32, 2) == 2) { go_on(); continue; } // .DIV: taken where a warp's threads have parted: for one thread, never
                if (!Target(at, t)) return;
                std::vector<StackEntry> inner = s;
                if (op == 0x944) {
                    if (const u32 back = ReturnAddress(at)) inner.push_back({StackEntry::Call, back}); // (without one: a jump)
                }
                end(cond ? Block::End::CondJump : Block::End::Jump, static_cast<u32>(t), std::move(inner));
                return;
            }
            case 0x950: { // RET.REL
                if (s.empty()) { Fail(at, "RET at " + Hex(at) + " outside a function"); return; }
                std::vector<StackEntry> t = s;
                const u32 target = t.back().target;
                t.pop_back();
                end(cond ? Block::End::CondJump : Block::End::Jump, target, std::move(t));
                return;
            }
            case 0x94D: // EXIT
                if (i.Bits(84, 2)) { Fail(at, "EXIT at " + Hex(at) + " of kind " + std::to_string(i.Bits(84, 2))); return; }
                end(cond ? Block::End::CondExit : Block::End::Exit, 0, s);
                return;
            case 0x95B: end(cond ? Block::End::CondKill : Block::End::Kill, 0, s); return;
            case 0x949: case 0x958: { // BRX, BRXU
                std::vector<std::pair<u32, i64>> entries;
                if (!JumpTable(at, i, i64{next} + i.Distance(), entries)) return;
                in.terminator = true;
                in.end = Block::End::Switch;
                std::vector<std::pair<u32, u32>> cases;
                std::set<u32> seen;
                for (auto [value, t] : entries)
                    if (seen.insert(value).second && t >= 0 && t < max_ && t % 16 == 0) cases.push_back({value, Push(static_cast<u32>(t), s)});
                const u32 after = cond ? Push(next, s) : next;
                Info& in2 = info[o];
                in2.cases = std::move(cases);
                in2.has_next = cond;
                in2.next = after;
                return;
            }
            case 0x343: case 0x943: case 0x94A: case 0x94C: case 0x952: case 0x95C: case 0x957: case 0x357: case 0x946:
                Fail(at, "control instruction " + Hex(op) + " at " + Hex(at) + " is not supported by the control-flow analysis yet");
                return;
            default: go_on(); continue;
            }
        }
    }
};

} // namespace

Cfg BuildAmpereCfg(const CodeReader& read, u32 max_bytes, const ConstantReader& constants) {
    Cfg cfg;
    cfg.ampere = true;
    Walker w(read, max_bytes, constants);
    w.Run();
    if (!w.error.empty()) { cfg.error = w.error; cfg.error_offset = w.error_offset; return cfg; }
    cfg.instruction_count = static_cast<u32>(w.info.size());
    for (u32 leader : w.leaders) {
        Block b;
        b.begin = leader;
        b.stack = w.info.at(leader).stack;
        for (u32 o = leader;;) {
            const Info& in = w.info.at(o);
            b.insns.push_back(o);
            b.end = o + 16;
            if (in.terminator) {
                b.end_kind = in.end;
                b.target = in.target;
                b.fallthrough = in.next;
                b.cases = in.cases;
                b.has_fallthrough = in.has_next;
                break;
            }
            if (w.leaders.count(in.next)) { b.end_kind = Block::End::Fallthrough; b.fallthrough = in.next; break; }
            o = in.next;
        }
        cfg.blocks.push_back(std::move(b));
    }
    std::sort(cfg.blocks.begin(), cfg.blocks.end(), [](const Block& a, const Block& b) { return a.begin < b.begin; });
    return cfg;
}

} // namespace nexus::gpu::shader
