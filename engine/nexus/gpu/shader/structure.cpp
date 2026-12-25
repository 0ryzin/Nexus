// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS: control flow of a shader program as loops, selections and breaks. Original NEXUS code.
#include "gpu/shader/structure.h"

#include <algorithm>
#include <map>

namespace nexus::gpu::shader {
namespace {

using E = Block::End;
constexpr u32 kNone = ~0u, kExitEdge = ~0u - 1, kKillEdge = ~0u - 2; // (the last two: ways out of the program without a block)

class Bits {
public:
    Bits() = default;
    Bits(u32 n, bool all) : w_((n + 63) / 64, all ? ~u64{0} : 0), all(all) {}
    bool Has(u32 k) const { return all || (w_[k / 64] >> (k % 64) & 1); }
    void Add(u32 k) { w_[k / 64] |= u64{1} << (k % 64); }
    // The set of everything leaves the other as it is.
    void And(const Bits& o) {
        if (o.all) return;
        if (all) { *this = o; return; }
        for (size_t k = 0; k < w_.size(); ++k) w_[k] &= o.w_[k];
    }
    u32 Count() const { u32 n = 0; for (u64 v : w_) for (; v; v &= v - 1) ++n; return n; }
    bool operator==(const Bits& o) const { return all == o.all && w_ == o.w_; }

private:
    std::vector<u64> w_;

public:
    bool all = false; // every block: a way that leads nowhere puts no condition on where the others meet
};

class Shaper {
public:
    explicit Shaper(const ir::Program& p) : p_(p), n_(static_cast<u32>(p.blocks.size())) {}

    bool Edges() {
        std::map<u32, u32> index;
        for (u32 k = 0; k < n_; ++k) index[p_.blocks[k].begin] = k;
        next_.resize(n_);
        auto to = [&](u32 k, u32 offset) {
            const auto it = index.find(offset);
            if (it == index.end()) return false;
            next_[k].push_back(it->second);
            return true;
        };
        for (u32 k = 0; k < n_; ++k) {
            const ir::Block& b = p_.blocks[k];
            switch (b.end) {
            case E::Exit: next_[k] = {kExitEdge}; break;
            case E::Kill: next_[k] = {kKillEdge}; break;
            case E::Jump: if (!to(k, b.target)) return false; break;
            case E::Fallthrough: if (!to(k, b.fallthrough)) return false; break;
            case E::CondJump: if (!to(k, b.target) || !to(k, b.fallthrough)) return false; break;
            case E::CondExit: next_[k] = {kExitEdge}; if (!to(k, b.fallthrough)) return false; break;
            case E::CondKill: next_[k] = {kKillEdge}; if (!to(k, b.fallthrough)) return false; break;
            case E::Switch: // the cases, then what all other values do
                for (const auto& [value, offset] : b.cases) if (!to(k, offset)) return false;
                if (!b.has_fallthrough) next_[k].push_back(kExitEdge);
                else if (!to(k, b.fallthrough)) return false;
                break;
            }
        }
        return n_ != 0;
    }

    // Loops: every way back has to lead to a block that is on every way to its start.
    bool Loops() {
        order_.clear();
        std::vector<u8> state(n_, 0);
        std::vector<std::pair<u32, u32>> stack{{0, 0}}, back;
        state[0] = 1;
        while (!stack.empty()) {
            auto& [b, k] = stack.back();
            if (k == next_[b].size()) { state[b] = 2; order_.push_back(b); stack.pop_back(); continue; }
            const u32 t = next_[b][k++];
            if (t >= n_) continue;
            if (state[t] == 1) back.push_back({b, t});
            else if (state[t] == 0) { state[t] = 1; stack.push_back({t, 0}); }
        }
        // (order_ is a post-order: the blocks a way leads to come first, but for the ways back)
        std::vector<std::vector<u32>> prev(n_);
        for (u32 b : order_) for (u32 t : next_[b]) if (t < n_) prev[t].push_back(b);
        std::vector<Bits> dom(n_, Bits(n_, true));
        dom[0] = Bits(n_, false);
        dom[0].Add(0);
        for (bool changed = true; changed;) {
            changed = false;
            for (auto it = order_.rbegin(); it != order_.rend(); ++it) {
                if (*it == 0) continue;
                Bits d(n_, true);
                for (u32 q : prev[*it]) d.And(dom[q]);
                if (!d.all) d.Add(*it);
                if (!(d == dom[*it])) { dom[*it] = d; changed = true; }
            }
        }
        for (auto [from, to] : back) {
            if (!dom[from].Has(to)) return false;
            Bits& in = loop_.try_emplace(to, Bits(n_, false)).first->second;
            in.Add(to);
            std::vector<u32> todo{from};
            while (!todo.empty()) {
                const u32 b = todo.back();
                todo.pop_back();
                if (in.Has(b)) continue;
                in.Add(b);
                for (u32 q : prev[b]) todo.push_back(q);
            }
        }
        return true;
    }
    bool HasLoops() const { return !loop_.empty(); }

    bool Run(std::vector<ShapeEvent>& out) {
        out_ = &out;
        limit_ = 3 * n_ + 32;
        Region(0, kNone, false);
        return ok_;
    }

private:
    struct Active { u32 header, after; };

    // For each block the blocks that every way from it goes through. `ways` says which ends count: 0 all, 1 those that are no
    // KIL, 2 none. The places around the active loops end a way (or, with `keep`, are places like others).
    std::vector<Bits> Meet(int ways, bool keep) const {
        std::vector<Bits> set(n_, Bits(n_, true));
        const Bits everything(n_, true), nothing(n_, false);
        std::vector<bool> special(n_);
        for (const Active& a : active_) {
            special[a.header] = true;
            if (a.after != kNone) special[a.after] = true;
        }
        if (keep) for (u32 k = 0; k < n_; ++k) if (special[k]) { set[k] = nothing; set[k].Add(k); }
        for (bool changed = true; changed;) {
            changed = false;
            for (u32 b : order_) {
                if (special[b]) continue;
                Bits s = everything;
                for (u32 t : next_[b])
                    s.And(t == kExitEdge ? (ways == 2 ? everything : nothing) : t == kKillEdge ? (ways ? everything : nothing) : set[t]);
                if (!s.all) s.Add(b);
                if (!(s == set[b])) { set[b] = s; changed = true; }
            }
        }
        return set;
    }
    u32 Nearest(const std::vector<u32>& to, const std::vector<Bits>& set, int ways) const {
        Bits s(n_, true);
        for (u32 t : to) s.And(t == kExitEdge ? Bits(n_, ways == 2) : t == kKillEdge ? Bits(n_, ways != 0) : set[t]);
        if (s.all) return kNone;
        u32 best = kNone, most = 0;
        for (u32 k = 0; k < n_; ++k)
            if (s.Has(k) && !set[k].all && set[k].Count() > most) { best = k; most = set[k].Count(); }
        return best;
    }
    u32 MeetingPlace(const std::vector<u32>& to) {
        if (meet_.size() != active_.size() + 1) meet_.resize(active_.size() + 1);
        std::vector<std::vector<Bits>>& sets = meet_.back();
        for (int ways = 0; ways < 3; ++ways) {
            if (sets.size() == static_cast<size_t>(ways)) sets.push_back(Meet(ways, false));
            if (const u32 at = Nearest(to, sets[ways], ways); at != kNone) return at;
        }
        return kNone;
    }
    u32 AfterLoop(u32 header) {
        const Bits& in = loop_.at(header);
        std::vector<u32> to;
        for (u32 b : order_)
            if (in.Has(b)) for (u32 t : next_[b]) if (t < n_ && !in.Has(t) && std::find(to.begin(), to.end(), t) == to.end()) to.push_back(t);
        if (to.empty()) return kNone;
        if (to.size() == 1) return to[0];
        for (int ways = 0; ways < 3; ++ways)
            if (const u32 at = Nearest(to, Meet(ways, true), ways); at != kNone) return at;
        for (u32 t : to) if (Special(t)) return t;
        return kNone;
    }
    bool Special(u32 b) const {
        for (const Active& a : active_) if (a.header == b || a.after == b) return true;
        return false;
    }
    void Put(ShapeEvent::Kind kind, u32 at = 0) { out_->push_back({kind, at, false, {}}); }

    // Writes the ways from `b` until `stop`; true when one of them gets there.
    bool Region(u32 b, u32 stop, bool inside) {
        while (ok_) {
            if (b == kExitEdge || b == kKillEdge) { Put(b == kExitEdge ? ShapeEvent::Exit : ShapeEvent::Kill); return false; }
            if (!inside) {
                if (b == stop) return true;
                if (!active_.empty() && b == active_.back().after) { Put(ShapeEvent::Break); return false; }
                if (!active_.empty() && b == active_.back().header) { Put(ShapeEvent::Continue); return false; }
                if (Special(b)) { ok_ = false; return false; } // out of two loops at once
                if (loop_.count(b)) {
                    const u32 after = AfterLoop(b);
                    Put(ShapeEvent::Loop);
                    active_.push_back({b, after});
                    meet_.resize(active_.size()); // what was known inside another loop is not true in this one
                    if (++depth_ > 200) { ok_ = false; return false; }
                    Region(b, kNone, true);
                    --depth_;
                    active_.pop_back();
                    meet_.resize(active_.size() + 1);
                    Put(ShapeEvent::EndLoop, after != kNone);
                    if (after == kNone) return false;
                    b = after;
                    continue;
                }
            }
            inside = false;
            if (++written_ > limit_) { ok_ = false; return false; }
            Put(ShapeEvent::Code, b);
            std::vector<u32> to = next_[b];
            std::sort(to.begin(), to.end());
            to.erase(std::unique(to.begin(), to.end()), to.end());
            if (to.size() == 1) { b = to[0]; continue; }
            if (++depth_ > 200) { ok_ = false; return false; }
            const u32 meet = MeetingPlace(to);
            bool live = false;
            if (p_.blocks[b].end != E::Switch) {
                Put(ShapeEvent::If, b);
                live |= Region(next_[b][0], meet, false);
                Put(ShapeEvent::Else);
                live |= Region(next_[b][1], meet, false);
                Put(ShapeEvent::EndIf, live);
            } else {
                Put(ShapeEvent::Switch, b);
                const auto& cases = p_.blocks[b].cases;
                for (u32 t : to) {
                    ShapeEvent c{ShapeEvent::Case, 0, next_[b].back() == t, {}};
                    for (size_t k = 0; k < cases.size(); ++k)
                        if (next_[b][k] == t && std::none_of(cases.begin(), cases.begin() + static_cast<std::ptrdiff_t>(k), [&](const auto& e) { return e.first == cases[k].first; }))
                            c.values.push_back(cases[k].first);
                    out_->push_back(c);
                    live |= Region(t, meet, false);
                }
                Put(ShapeEvent::EndSwitch, live);
            }
            --depth_;
            if (!live) return false;
            b = meet;
        }
        return false;
    }

    const ir::Program& p_;
    u32 n_;
    std::vector<std::vector<u32>> next_;
    std::vector<u32> order_;
    std::map<u32, Bits> loop_;
    std::vector<Active> active_;
    std::vector<std::vector<std::vector<Bits>>> meet_; // for each number of active loops, for each kind of way
    std::vector<ShapeEvent>* out_ = nullptr;
    u32 written_ = 0, limit_ = 0, depth_ = 0;
    bool ok_ = true;
};

} // namespace

std::vector<ShapeEvent> Structure(const ir::Program& p) {
    std::vector<ShapeEvent> out;
    Shaper s(p);
    if (!s.Edges() || !s.Loops() || !s.Run(out)) out.clear();
    return out;
}

bool HasLoop(const ir::Program& p) {
    Shaper s(p);
    return !s.Edges() || !s.Loops() || s.HasLoops();
}

} // namespace nexus::gpu::shader
