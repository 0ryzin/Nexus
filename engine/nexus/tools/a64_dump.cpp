// SPDX-License-Identifier: GPL-3.0-or-later
// Emits every form of the NEXUS AArch64 encoder (jit/a64_emit.h) over registers and immediates, one
// instruction per line: "<word>\t<assembly>". tools/a64_check.py assembles the text with llvm-mc and
// requires identical words. Constants (MovRI) are checked by running them: "=<value>" lines carry the
// sequence, which the script evaluates.
#include <cstdio>
#include <random>
#include <string>

#include "jit/a64_emit.h"

using namespace nexus;
using namespace nexus::jit::a64;

namespace {
Emitter e;
std::string R(unsigned r, bool w, bool sp = false) { return r == 31 ? (sp ? (w ? "sp" : "wsp") : (w ? "xzr" : "wzr")) : (w ? "x" : "w") + std::to_string(r); }
void Out(const std::string& t) { for (u32 v : e.code()) std::printf("%08x", v); std::printf("\t%s\n", t.c_str()); e.code().clear(); }
const char* const kShift[] = {"lsl", "lsr", "asr", "ror"};
const char* const kCond[] = {"eq", "ne", "hs", "lo", "mi", "pl", "vs", "vc", "hi", "ls", "ge", "lt", "gt", "le", "al"};
const char* const kLogic[] = {"and", "orr", "eor", "ands"};
const char* const kLogicN[] = {"bic", "orn", "eon", "bics"};
} // namespace

int main() {
    std::mt19937_64 rng(5);
    const unsigned regs[] = {0, 1, 7, 9, 18, 21, 28, 30, 31};
    for (int w = 0; w < 2; ++w) {
        const unsigned bits = w ? 64 : 32;
        for (unsigned d : regs) for (unsigned n : regs) for (unsigned m : regs) {
            const Reg D = static_cast<Reg>(d), N = static_cast<Reg>(n), M = static_cast<Reg>(m);
            const std::string s = " " + R(d, w) + ", " + R(n, w) + ", " + R(m, w);
            for (int sub = 0; sub < 2; ++sub) for (int f = 0; f < 2; ++f) {
                const unsigned sh = static_cast<unsigned>(rng() % 3), k = static_cast<unsigned>(rng() % bits);
                e.AddSub(sub, f, D, N, M, w, static_cast<Shift>(sh), k); Out(std::string(sub ? "sub" : "add") + (f ? "s" : "") + s + ", " + kShift[sh] + " #" + std::to_string(k));
                e.AdcSbc(sub, f, D, N, M, w); Out(std::string(sub ? "sbc" : "adc") + (f ? "s" : "") + s);
            }
            for (unsigned op = 0; op < 4; ++op) for (int inv = 0; inv < 2; ++inv) {
                const unsigned sh = static_cast<unsigned>(rng() % 4), k = static_cast<unsigned>(rng() % bits);
                e.Logical(static_cast<Logic>(op), D, N, M, w, inv, static_cast<Shift>(sh), k); Out((inv ? kLogicN : kLogic)[op] + s + ", " + kShift[sh] + " #" + std::to_string(k));
            }
            for (unsigned op = 0; op < 4; ++op) { e.ShiftV(static_cast<Shift>(op), D, N, M, w); Out(kShift[op] + s); }
            e.Mul(D, N, M, w); Out("mul" + s);
            e.Div(true, D, N, M, w); Out("sdiv" + s);
            e.Div(false, D, N, M, w); Out("udiv" + s);
            if (w) { e.Mulh(true, D, N, M); Out("smulh" + s); e.Mulh(false, D, N, M); Out("umulh" + s); }
            const unsigned c = static_cast<unsigned>(rng() % 15);
            e.Csel(D, N, M, static_cast<Cond>(c), w); Out("csel" + s + ", " + kCond[c]);
        }
        for (unsigned d : regs) for (unsigned n : regs) {
            const Reg D = static_cast<Reg>(d), N = static_cast<Reg>(n);
            const std::string z = " " + R(d, w) + ", " + R(n, w) + ", ";
            for (u32 imm : {0u, 1u, 0xFFFu, 0x1000u, 0xABC000u, 0xFFF000u}) for (int sub = 0; sub < 2; ++sub) for (int f = 0; f < 2; ++f) {
                e.AddSubImm(sub, f, D, N, imm, w);
                Out(std::string(sub ? "sub" : "add") + (f ? "s " : " ") + R(d, w, !f) + ", " + R(n, w, true) + ", #" + std::to_string(imm >= 0x1000 ? imm >> 12 : imm) + (imm >= 0x1000 ? ", lsl #12" : ", lsl #0"));
            }
            for (unsigned k = 0; k < bits; ++k) for (unsigned op = 0; op < 4; ++op) { e.ShiftI(static_cast<Shift>(op), D, N, k, w); Out(kShift[op] + z + "#" + std::to_string(k)); }
            for (int k = 0; k < 12; ++k) {
                const unsigned lsb = static_cast<unsigned>(rng() % bits), width = 1 + static_cast<unsigned>(rng() % (bits - lsb));
                e.Ubfx(D, N, lsb, width, w); Out("ubfx" + z + "#" + std::to_string(lsb) + ", #" + std::to_string(width));
                e.Sbfx(D, N, lsb, width, w); Out("sbfx" + z + "#" + std::to_string(lsb) + ", #" + std::to_string(width));
            }
        }
        // every logical immediate there is, and some values without one
        for (unsigned size = 2; size <= bits; size *= 2) for (unsigned ones = 1; ones < size; ++ones) for (unsigned r = 0; r < size; ++r) {
            const u64 m = size == 64 ? ~u64{0} : (u64{1} << size) - 1, run = (u64{1} << ones) - 1;
            u64 v = r ? ((run >> r) | (run << (size - r))) & m : run;
            for (unsigned k = size; k < bits; k *= 2) v |= v << k;
            const unsigned op = static_cast<unsigned>(rng() % 4);
            char t[64];
            std::snprintf(t, sizeof t, ", #0x%llx", static_cast<unsigned long long>(v));
            if (!e.LogicalImm(static_cast<Logic>(op), 3, 4, v, w)) { std::printf("missing\t%s%s\n", kLogic[op], t); continue; }
            Out(std::string(kLogic[op]) + " " + R(3, w) + ", " + R(4, w) + t);
        }
        for (u64 v : {u64{0}, ~u64{0}, u64{5}, u64{0x1234}, u64{0xFFFF0001}}) if (w && EncodeBitmask(v, true) >= 0) std::printf("wrong\t0x%llx\n", static_cast<unsigned long long>(v));
        // compare-and-branch and branches, forwards and backwards
        for (int back = 0; back < 2; ++back) for (int nz = 0; nz < 2; ++nz) {
            Label l;
            if (back) e.Bind(l); 
            e.MovRR(1, 2);
            e.Cbz(nz, 5, l, w);
            e.Bcond(Cond::HI, l);
            e.B(l);
            e.MovRR(1, 2);
            if (!back) e.Bind(l);
            const int d1 = back ? -4 : 16, d2 = back ? -8 : 12, d3 = back ? -12 : 8;
            Out("mov x1, x2; " + std::string(nz ? "cbnz " : "cbz ") + R(5, w) + ", #" + std::to_string(d1) + "; b.hi #" + std::to_string(d2) + "; b #" + std::to_string(d3) + "; mov x1, x2");
        }
    }
    const char* const ld[] = {"ldrb w", "ldrh w", "ldr w", "ldr x"};
    const char* const st[] = {"strb w", "strh w", "str w", "str x"};
    for (unsigned t : regs) for (unsigned b : regs) for (unsigned k = 0; k < 4; ++k) {
        const std::string rt = t == 31 ? "zr" : std::to_string(t);
        for (u32 off : {0u, 1u, 100u, 4095u}) {
            e.Load(static_cast<Reg>(t), static_cast<Reg>(b), off << k, k); Out(ld[k] + rt + ", [" + R(b, true, true) + ", #" + std::to_string(off << k) + "]");
            e.Store(static_cast<Reg>(t), static_cast<Reg>(b), off << k, k); Out(st[k] + rt + ", [" + R(b, true, true) + ", #" + std::to_string(off << k) + "]");
        }
        for (unsigned x : regs) {
            e.LoadR(static_cast<Reg>(t), static_cast<Reg>(b), static_cast<Reg>(x), k); Out(ld[k] + rt + ", [" + R(b, true, true) + ", " + R(x, true) + "]");
            e.StoreR(static_cast<Reg>(t), static_cast<Reg>(b), static_cast<Reg>(x), k); Out(st[k] + rt + ", [" + R(b, true, true) + ", " + R(x, true) + "]");
        }
    }
    for (i32 off : {-512, -96, 0, 16, 504}) {
        const std::string o = std::to_string(off);
        e.Ldp(3, 4, 2, off); Out("ldp x3, x4, [x2, #" + o + "]");
        e.Stp(21, 22, 31, off); Out("stp x21, x22, [sp, #" + o + "]");
        e.StpPre(29, 30, 31, off); Out("stp x29, x30, [sp, #" + o + "]!");
        e.LdpPost(29, 30, 31, off); Out("ldp x29, x30, [sp], #" + o);
    }
    const char* const lx[] = {"ldaxrb w", "ldaxrh w", "ldaxr w", "ldaxr x"};
    const char* const sx[] = {"stlxrb w", "stlxrh w", "stlxr w", "stlxr x"};
    for (unsigned k = 0; k < 4; ++k) {
        e.Ldaxr(2, 5, k); Out(lx[k] + std::string("2, [x5]"));
        e.Stlxr(3, 17, 31, k); Out(sx[k][5] == 'b' || sx[k][5] == 'h' ? std::string(sx[k], 6) + " w3, w17, [sp]" : std::string("stlxr w3, ") + sx[k][6] + "17, [sp]");
    }
    e.DmbIsh(); Out("dmb ish");
    e.DmbIshLd(); Out("dmb ishld");
    e.DmbIshSt(); Out("dmb ishst");
    e.ReadNzcv(9); Out("mrs x9, nzcv");
    e.WriteNzcv(9); Out("msr nzcv, x9");
    e.Blr(16); Out("blr x16");
    for (unsigned t : {0u, 3u, 31u}) for (u32 off : {0u, 16u, 65520u}) {
        e.LoadQ(static_cast<Reg>(t), 19, off); Out("ldr q" + std::to_string(t) + ", [x19, #" + std::to_string(off) + "]");
        e.StoreQ(static_cast<Reg>(t), 19, off); Out("str q" + std::to_string(t) + ", [x19, #" + std::to_string(off) + "]");
        e.LoadQR(static_cast<Reg>(t), 4, 9); Out("ldr q" + std::to_string(t) + ", [x4, x9]");
        e.StoreQR(static_cast<Reg>(t), 4, 9); Out("str q" + std::to_string(t) + ", [x4, x9]");
    }
    for (int w = 0; w < 2; ++w) { e.Clz(3, 4, w); Out("clz " + R(3, w) + ", " + R(4, w)); e.Rev(3, 4, w); Out("rev " + R(3, w) + ", " + R(4, w)); }
    e.Br(16); Out("br x16");
    e.Ret(); Out("ret");
    auto constant = [&](u64 v) { e.MovRI(6, v); for (u32 x : e.code()) std::printf("%08x", x); std::printf("\t=%llx\n", static_cast<unsigned long long>(v)); e.code().clear(); };
    for (u64 v : {u64{0}, ~u64{0}, u64{1}, u64{0xFFFF}, u64{0x10000}, u64{0xFFFFFFFF}, u64{0xFFFF0000}, u64{0x80000000}, u64{0x1234FFFF}, u64{0xFFFFFFFF80000000}, u64{0x0001000200030004}, u64{0xFFFF0000FFFF0000}, u64{0x5555555555555555}, u64{0xFFFF1234FFFFFFFF}, u64{0x123456789ABCDEF0}}) constant(v);
    for (int i = 0; i < 3000; ++i) { u64 v = rng(); for (int h = 0; h < 4; ++h) { const u64 m = u64{0xFFFF} << (16 * h); switch (rng() % 4) { case 0: v &= ~m; break; case 1: v |= m; break; default: break; } } constant(v); }
    return 0;
}
