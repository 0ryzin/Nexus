// SPDX-License-Identifier: GPL-3.0-or-later
// Tests for the NEXUS floating-point core (cpu/softfloat.cpp), with two independent oracles:
//  1. vectors from tools/fp_oracle.py: exact rational arithmetic following the Arm pseudocode,
//     covering half/single/double, all rounding modes, flush-to-zero, default NaN, NaN propagation,
//     exception flags, comparisons, max/min, round-to-integral, conversions, fixed-point conversions;
//  2. the host FPU, for single and double arithmetic in all four rounding modes (results bit-exact
//     for non-NaN, flags except Underflow whose detection point differs between x86 and Arm).
//   test_fp <vectors file>
#include <cfenv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <random>
#include <string>

#include "cpu/softfloat.h"

using namespace nexus;
using namespace nexus::cpu::fp;

namespace {
int g_fail = 0;
long g_checks = 0;

Fmt F(char c) { return c == 'h' ? Fmt::Half : c == 's' ? Fmt::Single : Fmt::Double; }

int Vectors(const char* path) {
    std::ifstream in(path);
    if (!in) { std::printf("cannot open %s\n", path); return 1; }
    std::string line;
    long n = 0;
    while (std::getline(in, line)) {
        char op[16], fc, extra[32];
        unsigned fpcr, flags_exp;
        unsigned long long a, b, c, res_exp;
        if (std::sscanf(line.c_str(), "%15s %c %x %llx %llx %llx %31s -> %llx %x", op, &fc, &fpcr, &a, &b, &c, extra, &res_exp, &flags_exp) != 9) {
            std::printf("bad vector line: %s\n", line.c_str());
            return 1;
        }
        const Fmt f = F(fc);
        Ctx ctx;
        ctx.fpcr = fpcr;
        u64 got = 0;
        const std::string o = op;
        int p[4] = {0, 0, 0, 0};
        if (o == "tofix" || o == "fromfix") std::sscanf(extra, "%d,%d,%d,%d", &p[0], &p[1], &p[2], &p[3]);
        if (o == "add") got = Add(f, a, b, ctx);
        else if (o == "sub") got = Sub(f, a, b, ctx);
        else if (o == "mul") got = Mul(f, a, b, ctx);
        else if (o == "div") got = Div(f, a, b, ctx);
        else if (o == "fma") got = MulAdd(f, c, a, b, ctx);
        else if (o == "sqrt") got = Sqrt(f, a, ctx);
        else if (o == "max") got = Max(f, a, b, ctx);
        else if (o == "min") got = Min(f, a, b, ctx);
        else if (o == "maxnm") got = MaxNum(f, a, b, ctx);
        else if (o == "minnm") got = MinNum(f, a, b, ctx);
        else if (o == "cmp") got = Compare(f, a, b, false, ctx);
        else if (o == "cmpe") got = Compare(f, a, b, true, ctx);
        else if (o == "rint") got = RoundInt(f, a, static_cast<Rnd>(std::atoi(extra)), false, ctx);
        else if (o == "rintx") got = RoundInt(f, a, static_cast<Rnd>(std::atoi(extra)), true, ctx);
        else if (o == "cvt") got = Convert(f, F(extra[0]), a, ctx);
        else if (o == "tofix") got = ToFixed(f, a, p[0], p[1], p[2], static_cast<Rnd>(p[3]), ctx);
        else if (o == "fromfix") got = FromFixed(f, a, p[0], p[1], p[2], static_cast<Rnd>(p[3]), ctx);
        else { std::printf("unknown op %s\n", op); return 1; }
        ++g_checks; ++n;
        if (got != res_exp || ctx.flags != flags_exp) {
            if (++g_fail <= 25)
                std::printf("FAIL %s\n   got %llx flags %x, expected %llx flags %x\n", line.c_str(), (unsigned long long)got, ctx.flags,
                            res_exp, flags_exp);
        }
    }
    std::printf("vectors: %ld lines\n", n);
    return 0;
}

// ---- host FPU cross-check ----
u64 Bd(double d) { u64 b; std::memcpy(&b, &d, 8); return b; }
u64 Bf(float d) { u32 b; std::memcpy(&b, &d, 4); return b; }
double Dd(u64 b) { double d; std::memcpy(&d, &b, 8); return d; }
float Df(u64 b) { u32 x = static_cast<u32>(b); float d; std::memcpy(&d, &x, 4); return d; }

u64 RandBits(std::mt19937_64& r, bool dbl) {
    const u64 k = r() % 8, v = r();
    if (dbl) {
        const u64 s = v & 0x8000000000000000ull, fr = v & 0xFFFFFFFFFFFFFull;
        switch (k) {
        case 0: return s | fr;
        case 1: return s | (0x7FEull << 52) | fr;
        case 2: return s | (static_cast<u64>(1020 + r() % 8) << 52) | fr;
        case 3: return s | (static_cast<u64>(1 + r() % 4) << 52) | fr;
        default: return v;
        }
    }
    const u32 w = static_cast<u32>(v), s = w & 0x80000000u, fr = w & 0x7FFFFFu;
    switch (k) {
    case 0: return s | fr;
    case 1: return s | (0xFEu << 23) | fr;
    case 2: return s | (static_cast<u32>(124 + r() % 8) << 23) | fr;
    case 3: return s | (static_cast<u32>(1 + r() % 4) << 23) | fr;
    default: return w;
    }
}

void HostCheck(long iterations) {
    std::mt19937_64 r(7);
    const int modes[4] = {FE_TONEAREST, FE_UPWARD, FE_DOWNWARD, FE_TOWARDZERO};
    for (long it = 0; it < iterations; ++it) {
        const bool d = r() & 1;
        const int m = static_cast<int>(r() % 4), op = static_cast<int>(r() % 6);
        const u64 a = RandBits(r, d), b = RandBits(r, d), c3 = RandBits(r, d);
        const Fmt f = d ? Fmt::Double : Fmt::Single;
        Ctx c;
        c.fpcr = static_cast<u32>(m) << 22;
        u64 got = 0, exp = 0;
        std::fesetround(modes[m]);
        std::feclearexcept(FE_ALL_EXCEPT);
        volatile double da = Dd(a), db = Dd(b), dc = Dd(c3);
        volatile float fa = Df(a), fb = Df(b), fc = Df(c3);
        switch (op) {
        case 0: got = Add(f, a, b, c); exp = d ? Bd(da + db) : Bf(fa + fb); break;
        case 1: got = Sub(f, a, b, c); exp = d ? Bd(da - db) : Bf(fa - fb); break;
        case 2: got = Mul(f, a, b, c); exp = d ? Bd(da * db) : Bf(fa * fb); break;
        case 3: got = Div(f, a, b, c); exp = d ? Bd(da / db) : Bf(fa / fb); break;
        case 4: got = Sqrt(f, a, c); exp = d ? Bd(std::sqrt(da)) : Bf(std::sqrt(fa)); break;
        default: got = MulAdd(f, c3, a, b, c); exp = d ? Bd(std::fma(da, db, dc)) : Bf(std::fmaf(fa, fb, fc)); break;
        }
        const int hf = std::fetestexcept(FE_ALL_EXCEPT);
        u32 hflags = 0;
        if (hf & FE_INVALID) hflags |= kIOC;
        if (hf & FE_DIVBYZERO) hflags |= kDZC;
        if (hf & FE_OVERFLOW) hflags |= kOFC;
        if (hf & FE_INEXACT) hflags |= kIXC;
        std::fesetround(FE_TONEAREST);
        const bool nan = d ? std::isnan(Dd(exp)) : std::isnan(Df(exp));
        bool bad = false;
        if (nan) bad = !(d ? std::isnan(Dd(got)) : std::isnan(Df(got)));
        else bad = got != exp;
        if ((c.flags & (kIOC | kDZC | kOFC | kIXC)) != hflags) bad = true;
        ++g_checks;
        if (bad && ++g_fail <= 25)
            std::printf("HOST FAIL op%d %c mode%d a=%llx b=%llx c=%llx got=%llx exp=%llx flags=%x host=%x\n", op, d ? 'd' : 's', m,
                        (unsigned long long)a, (unsigned long long)b, (unsigned long long)c3, (unsigned long long)got,
                        (unsigned long long)exp, c.flags, hflags);
    }
    std::fesetround(FE_TONEAREST);
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 2) { std::printf("usage: test_fp <vectors>\n"); return 2; }
    if (Vectors(argv[1])) return 2;
    HostCheck(3000000);
    std::printf("fp: %ld checks, %d failures\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
