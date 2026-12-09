// SPDX-License-Identifier: GPL-3.0-or-later
// Checks FRECPE / FRSQRTE / URECPE / URSQRTE / FRECPX. (Independent check: tools/hw_check_a64.cpp on Arm hardware.) There is no independent oracle for the estimate tables
// (they are defined by pseudocode), so this checks (1) known architectural results and (2) the
// architectural accuracy bound: the estimate is within 2^-8 relative error of the exact value.
#include <cmath>
#include <cstdio>
#include <cstring>
#include <random>

#include "cpu/softfloat.h"

using namespace nexus;
using namespace nexus::cpu::fp;

static u32 Bits(float f) { u32 u; std::memcpy(&u, &f, 4); return u; }
static float Flt(u32 u) { float f; std::memcpy(&f, &u, 4); return f; }
static u64 Bits(double f) { u64 u; std::memcpy(&u, &f, 8); return u; }
static double Dbl(u64 u) { double f; std::memcpy(&f, &u, 8); return f; }

int main() {
    int fails = 0;
    auto check = [&](bool ok, const char* what) { if (!ok) { std::printf("FAIL %s\n", what); ++fails; } };
    Ctx c;
    check(RecipEstimate(Fmt::Single, Bits(1.0f), c) == 0x3F7F8000, "frecpe(1.0f) == 0x3F7F8000");
    check(RecipEstimate(Fmt::Single, Bits(2.0f), c) == 0x3EFF8000, "frecpe(2.0f) == 0x3EFF8000");
    check(RSqrtEstimate(Fmt::Single, Bits(1.0f), c) == 0x3F7F8000, "frsqrte(1.0f) == 0x3F7F8000");
    check(URecipEstimate(0x80000000u) == 0xFF800000u, "urecpe(0x80000000)");
    check(URecipEstimate(0x7FFFFFFFu) == 0xFFFFFFFFu, "urecpe small -> all ones");
    check(URSqrtEstimate(0x3FFFFFFFu) == 0xFFFFFFFFu, "ursqrte small -> all ones");
    c = Ctx{};
    check(RecipEstimate(Fmt::Single, 0, c) == 0x7F800000 && (c.flags & kDZC), "frecpe(+0) = +inf, DZC");
    c = Ctx{};
    check(RSqrtEstimate(Fmt::Single, Bits(-4.0f), c) == 0x7FC00000 && (c.flags & kIOC), "frsqrte(<0) = default NaN, IOC");
    // FRECPX (FPRecpX): exponent field inverted, fraction cleared; zero exponent -> largest finite.
    c = Ctx{};
    check(RecipExponent(Fmt::Single, Bits(1.0f), c) == Bits(2.0f), "frecpx(1.0) = 2.0");
    check(RecipExponent(Fmt::Single, Bits(-3.0f), c) == Bits(-1.0f), "frecpx(-3.0) = -1.0");
    check(RecipExponent(Fmt::Single, 0, c) == 0x7F000000u, "frecpx(+0) = max finite exponent");
    check(RecipExponent(Fmt::Single, 0x7F800000u, c) == 0, "frecpx(+inf) = +0");
    check(RecipExponent(Fmt::Double, Bits(0.25), c) == Bits(8.0), "frecpx(0.25) = 8.0 (double)");
    check(c.flags == 0, "frecpx sets no flags on these");
    c = Ctx{};
    check(RecipExponent(Fmt::Single, 0x7F800001u, c) == 0x7FC00001u && (c.flags & kIOC), "frecpx(sNaN) quiets, IOC");
    std::mt19937_64 rng(7);
    long n = 0;
    for (int i = 0; i < 2000000; ++i) {
        const u32 raw = static_cast<u32>(rng());
        const float x = Flt(raw & 0x7FFFFFFFu);
        if (!std::isnormal(x)) continue;
        Ctx k;
        const float e = Flt(static_cast<u32>(RecipEstimate(Fmt::Single, raw & 0x7FFFFFFFu, k)));
        if (std::isnormal(e) && std::fabs(static_cast<double>(e) * x - 1.0) > 1.0 / 256.0 + 1e-9) { if (++fails < 10) std::printf("FAIL recip accuracy x=%g e=%g\n", x, e); }
        Ctx k2;
        const float r = Flt(static_cast<u32>(RSqrtEstimate(Fmt::Single, raw & 0x7FFFFFFFu, k2)));
        if (std::isnormal(r) && std::fabs(static_cast<double>(r) * r * x - 1.0) > 1.0 / 128.0) { if (++fails < 10) std::printf("FAIL rsqrt accuracy x=%g r=%g\n", x, r); }
        ++n;
        const u64 d = rng() & 0x7FFFFFFFFFFFFFFFull;
        const double xd = Dbl(d);
        if (!std::isnormal(xd) || std::fabs(xd) > 1e300 || std::fabs(xd) < 1e-300) continue;
        Ctx k3;
        const double ed = Dbl(RecipEstimate(Fmt::Double, d, k3));
        if (std::fabs(ed * xd - 1.0) > 1.0 / 256.0 + 1e-12) { if (++fails < 10) std::printf("FAIL recip double x=%g\n", xd); }
    }
    std::printf("recip: %ld values checked, %d failures\n", n, fails);
    return fails ? 1 : 0;
}
