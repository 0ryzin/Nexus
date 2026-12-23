// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS recompiler: the back ends' plan of a block (see plan.h).
#include "jit/plan.h"

#include <algorithm>

namespace nexus::jit {

namespace {
bool Repeatable(Opc o) { return o == Opc::AddF || o == Opc::SubF || o == Opc::LogicF; }
} // namespace

CondSource SourceOf(const Block& b, const Plan& p, u32 h) {
    const Inst& x = b.code[h];
    if (x.op != Opc::CondHolds || !p.skip[h]) return {CondSource::Value, h, 0};
    const Inst& n = b.code[x.a];
    if (n.op == Opc::Nzcv && p.skip[x.a]) return {CondSource::Flags, n.a, x.aux};
    return {CondSource::Packed, x.a, x.aux};
}

Plan MakePlan(const Block& b, bool (*cond_ok)(Opc, unsigned)) {
    const u32 n = static_cast<u32>(b.code.size());
    Plan p;
    p.skip.assign(n, false);
    p.last.resize(n);
    for (u32 i = 0; i < n; ++i) p.last[i] = i;
    // Each step asks whether every user of a value is of a kind; uses[v] counts them, other[v] says that one is not.
    std::vector<u32> uses(n, 0);
    std::vector<u8> other(n, 0);
    const auto each_use = [&](auto&& f) {
        for (u32 i = 0; i < n; ++i) {
            const Inst& x = b.code[i];
            const u32 ops[3] = {x.a, x.b, x.c};
            for (int k = 0, e = NumOperands(x.op); k < e; ++k) f(ops[k], i, x, k);
        }
    };
    // conditions only used to choose: tested there
    each_use([&](u32 v, u32, const Inst& u, int k) {
        ++uses[v];
        other[v] |= !((u.op == Opc::Select && k == 0) || u.op == Opc::SkipUnless || u.op == Opc::InterpIf);
    });
    for (u32 i = 0; i < n; ++i) if (b.code[i].op == Opc::CondHolds && uses[i]) p.skip[i] = !other[i];
    // flags that are only stored or tested: no packed form
    std::fill(other.begin(), other.end(), u8{0});
    each_use([&](u32 v, u32 i, const Inst& u, int) {
        if (b.code[v].op == Opc::Nzcv) other[v] |= !(u.op == Opc::SetNZCV || (u.op == Opc::CondHolds && p.skip[i] && cond_ok(b.code[b.code[v].a].op, u.aux)));
    });
    for (u32 i = 0; i < n; ++i) if (b.code[i].op == Opc::Nzcv && Repeatable(b.code[b.code[i].a].op)) p.skip[i] = !other[i];
    // an operation nobody wants the result or the packed flags of
    each_use([&](u32 v, u32 i, const Inst& u, int) { if (Repeatable(b.code[v].op)) other[v] |= !(u.op == Opc::Nzcv && p.skip[i]); });
    for (u32 i = 0; i < n; ++i) if (Repeatable(b.code[i].op)) p.skip[i] = !other[i];

    if (n && b.code[n - 1].op == Opc::Exit && b.code[n - 1].aux == 1) p.leave = Plan::Indirect;
    else if (n >= 2 && b.code[n - 1].op == Opc::Exit && b.code[n - 2].op == Opc::SetPC) {
        const u32 v = b.code[n - 2].a;
        const Inst& s = b.code[v];
        if (s.op == Opc::Const) { p.leave = Plan::Direct; p.target = s.imm; }
        else if (s.op == Opc::Select && uses[v] == 1 && b.code[s.b].op == Opc::Const && b.code[s.c].op == Opc::Const) {
            p.leave = Plan::Either;
            p.exit_select = v;
            p.target = b.code[s.b].imm;
            p.target_else = b.code[s.c].imm;
            p.skip[v] = true;
        } else p.leave = Plan::Indirect;
        p.skip[n - 2] = p.leave != Plan::Indirect; // (the exit stores the PC)
    }

    // who really reads what, and until when
    auto read = [&](u32 v, u32 at) { p.last[v] = std::max(p.last[v], at); };
    auto read_flags_of = [&](u32 f, u32 at) { read(b.code[f].a, at); if (b.code[f].op != Opc::LogicF) read(b.code[f].b, at); };
    auto read_cond = [&](u32 h, u32 at) {
        const CondSource c = SourceOf(b, p, h);
        if (c.kind == CondSource::Flags) read_flags_of(c.v, at); else read(c.v, at);
    };
    p.calls_before.assign(n + 1, 0);
    for (u32 i = 0; i < n; ++i) {
        const Inst& x = b.code[i];
        p.calls_before[i + 1] = p.calls_before[i] + MayStop(x.op);
        if (p.skip[i]) continue;
        if (x.op == Opc::Select) { read_cond(x.a, i); read(x.b, i); read(x.c, i); continue; }
        if (x.op == Opc::SkipUnless || x.op == Opc::InterpIf) { read_cond(x.a, i); continue; }
        if (x.op == Opc::SetNZCV && b.code[x.a].op == Opc::Nzcv && p.skip[x.a]) { read_flags_of(b.code[x.a].a, i); continue; }
        if (x.op == Opc::Exit) { if (p.leave == Plan::Either) read_cond(b.code[p.exit_select].a, i); continue; }
        const u32 ops[3] = {x.a, x.b, x.c};
        for (int k = 0; k < NumOperands(x.op); ++k) read(ops[k], i);
    }
    return p;
}

} // namespace nexus::jit
