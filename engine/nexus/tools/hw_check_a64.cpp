// SPDX-License-Identifier: GPL-3.0-or-later
// Hardware differential check (built and run only on an AArch64 host, e.g. the arm64 CI runner).
//
// Executes the SAME instruction word on the host's Arm CPU and on the NEXUS interpreter with the
// same inputs and the same FPCR, and compares the whole destination register (including the zeroed
// upper half for scalar forms) and the FPSR cumulative flags. The hardware shares nothing with
// NEXUS's code, so this is an independent oracle for every instruction listed below. It is the
// check that closes the gap for FRECPE/FRSQRTE/URECPE/URSQRTE (whose tables NEXUS implements from
// pseudocode) and FRSQRTS (whose Python oracle shares NEXUS's formulation).
//
// Why another Arm core is a valid reference for the Switch's Cortex-A57: the results of these
// instructions are fully defined by the Arm architecture for FPCR.AH = 0 (the only setting the
// A57 has). Later extensions that change them (FEAT_AFP, FEAT_RPRES) only apply with FPCR.AH = 1,
// which this tool never sets. What this check cannot cover: implementation-defined values such as
// CTR_EL0, which differ between cores.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <string>
#include <vector>

#include "cpu/a64_interp.h"

using namespace nexus;

#if !defined(__aarch64__)
#error "hw_check_a64 runs instructions natively: build it on an AArch64 host"
#endif

namespace {

struct Out {
    u64 lo = 0, hi = 0;
    u32 fpsr = 0;
};

// Runs `.inst WORD` with V1, V2, V3 = inputs (upper halves zero), V0 = all ones beforehand.
using NativeFn = Out (*)(const u64* in, u32 fpcr);

// Runs `.inst WORD` with V1, V2, V3 = in[0..5] (low, high) and V0 = in[6..7] beforehand.
#define NATIVE(WORD)                                                                                  \
    [](const u64* in, u32 fpcr) -> Out {                                                              \
        Out o;                                                                                        \
        u64 s = 0;                                                                                    \
        asm volatile("msr fpcr, %[fc]\n\tmsr fpsr, xzr\n\t"                                           \
                     "fmov d1, %[a0]\n\tmov v1.d[1], %[a1]\n\t"                                       \
                     "fmov d2, %[b0]\n\tmov v2.d[1], %[b1]\n\t"                                       \
                     "fmov d3, %[c0]\n\tmov v3.d[1], %[c1]\n\t"                                       \
                     "fmov d0, %[z0]\n\tmov v0.d[1], %[z1]\n\t"                                       \
                     ".inst " #WORD "\n\t"                                                            \
                     "mrs %[s], fpsr\n\tmsr fpcr, xzr\n\t"                                            \
                     "fmov %[lo], d0\n\tmov %[hi], v0.d[1]\n\t"                                       \
                     : [lo] "=&r"(o.lo), [hi] "=&r"(o.hi), [s] "=&r"(s)                               \
                     : [a0] "r"(in[0]), [a1] "r"(in[1]), [b0] "r"(in[2]), [b1] "r"(in[3]),            \
                       [c0] "r"(in[4]), [c1] "r"(in[5]), [z0] "r"(in[6]), [z1] "r"(in[7]),            \
                       [fc] "r"(u64{fpcr})                                                            \
                     : "v0", "v1", "v2", "v3", "memory");                                             \
        o.fpsr = static_cast<u32>(s);                                                                 \
        return o;                                                                                     \
    }

enum class In : u8 { H, S, D, S2, U2, B, Q }; // input element format (S2: two single lanes, U2: two u32,
                                            // B: 64 integer bits with lane-boundary values mixed in,
                                            // Q: 128 random bits, destination random too)

struct Case {
    const char* name;
    u32 word;
    In in;
    int nsrc;
    bool estimate; // gets the structured exponent x mantissa-top-bits sweep
    NativeFn native;
};

// Words from llvm-mc for the mnemonic in the name column; the same word is used on both sides.
const Case kCases[] = {
    {"frecpe s0, s1", 0x5ea1d820, In::S, 1, true, NATIVE(0x5ea1d820)},
    {"frecpe d0, d1", 0x5ee1d820, In::D, 1, true, NATIVE(0x5ee1d820)},
    {"frsqrte s0, s1", 0x7ea1d820, In::S, 1, true, NATIVE(0x7ea1d820)},
    {"frsqrte d0, d1", 0x7ee1d820, In::D, 1, true, NATIVE(0x7ee1d820)},
    {"frecpe v0.2s, v1.2s", 0x0ea1d820, In::S2, 1, false, NATIVE(0x0ea1d820)},
    {"urecpe v0.2s, v1.2s", 0x0ea1c820, In::U2, 1, false, NATIVE(0x0ea1c820)},
    {"ursqrte v0.2s, v1.2s", 0x2ea1c820, In::U2, 1, false, NATIVE(0x2ea1c820)},
    {"frecps s0, s1, s2", 0x5e22fc20, In::S, 2, false, NATIVE(0x5e22fc20)},
    {"frecps d0, d1, d2", 0x5e62fc20, In::D, 2, false, NATIVE(0x5e62fc20)},
    {"frsqrts s0, s1, s2", 0x5ea2fc20, In::S, 2, false, NATIVE(0x5ea2fc20)},
    {"frsqrts d0, d1, d2", 0x5ee2fc20, In::D, 2, false, NATIVE(0x5ee2fc20)},
    {"frsqrts v0.2s, v1.2s, v2.2s", 0x0ea2fc20, In::S2, 2, false, NATIVE(0x0ea2fc20)},
    {"fadd s0, s1, s2", 0x1e222820, In::S, 2, false, NATIVE(0x1e222820)},
    {"fadd d0, d1, d2", 0x1e622820, In::D, 2, false, NATIVE(0x1e622820)},
    {"fsub d0, d1, d2", 0x1e623820, In::D, 2, false, NATIVE(0x1e623820)},
    {"fmul s0, s1, s2", 0x1e220820, In::S, 2, false, NATIVE(0x1e220820)},
    {"fmul d0, d1, d2", 0x1e620820, In::D, 2, false, NATIVE(0x1e620820)},
    {"fdiv s0, s1, s2", 0x1e221820, In::S, 2, false, NATIVE(0x1e221820)},
    {"fdiv d0, d1, d2", 0x1e621820, In::D, 2, false, NATIVE(0x1e621820)},
    {"fsqrt s0, s1", 0x1e21c020, In::S, 1, false, NATIVE(0x1e21c020)},
    {"fsqrt d0, d1", 0x1e61c020, In::D, 1, false, NATIVE(0x1e61c020)},
    {"fmadd s0, s1, s2, s3", 0x1f020c20, In::S, 3, false, NATIVE(0x1f020c20)},
    {"fmadd d0, d1, d2, d3", 0x1f420c20, In::D, 3, false, NATIVE(0x1f420c20)},
    {"fmulx d0, d1, d2", 0x5e62dc20, In::D, 2, false, NATIVE(0x5e62dc20)},
    {"fmaxnm d0, d1, d2", 0x1e626820, In::D, 2, false, NATIVE(0x1e626820)},
    {"fmin s0, s1, s2", 0x1e225820, In::S, 2, false, NATIVE(0x1e225820)},
    {"frintx d0, d1", 0x1e674020, In::D, 1, false, NATIVE(0x1e674020)},
    {"frinti s0, s1", 0x1e27c020, In::S, 1, false, NATIVE(0x1e27c020)},
    {"fcvt s0, d1", 0x1e624020, In::D, 1, false, NATIVE(0x1e624020)},
    {"fcvt d0, s1", 0x1e22c020, In::S, 1, false, NATIVE(0x1e22c020)},
    {"fcvt h0, s1", 0x1e23c020, In::S, 1, false, NATIVE(0x1e23c020)},
    {"fcvt s0, h1", 0x1ee24020, In::H, 1, false, NATIVE(0x1ee24020)},
    {"fcvt h0, d1", 0x1e63c020, In::D, 1, false, NATIVE(0x1e63c020)},
    {"fcvtxn s0, d1", 0x7e616820, In::D, 1, false, NATIVE(0x7e616820)},
    // Cryptography Extension (128-bit operands; these also read the destination)
    {"aese v0.16b, v1.16b", 0x4e284820, In::Q, 3, false, NATIVE(0x4e284820)},
    {"aesd v0.16b, v1.16b", 0x4e285820, In::Q, 3, false, NATIVE(0x4e285820)},
    {"aesmc v0.16b, v1.16b", 0x4e286820, In::Q, 3, false, NATIVE(0x4e286820)},
    {"aesimc v0.16b, v1.16b", 0x4e287820, In::Q, 3, false, NATIVE(0x4e287820)},
    {"sha1c q0, s1, v2.4s", 0x5e020020, In::Q, 3, false, NATIVE(0x5e020020)},
    {"sha1p q0, s1, v2.4s", 0x5e021020, In::Q, 3, false, NATIVE(0x5e021020)},
    {"sha1m q0, s1, v2.4s", 0x5e022020, In::Q, 3, false, NATIVE(0x5e022020)},
    {"sha1su0 v0.4s, v1.4s, v2.4s", 0x5e023020, In::Q, 3, false, NATIVE(0x5e023020)},
    {"sha1h s0, s1", 0x5e280820, In::Q, 3, false, NATIVE(0x5e280820)},
    {"sha1su1 v0.4s, v1.4s", 0x5e281820, In::Q, 3, false, NATIVE(0x5e281820)},
    {"sha256h q0, q1, v2.4s", 0x5e024020, In::Q, 3, false, NATIVE(0x5e024020)},
    {"sha256h2 q0, q1, v2.4s", 0x5e025020, In::Q, 3, false, NATIVE(0x5e025020)},
    {"sha256su0 v0.4s, v1.4s", 0x5e282820, In::Q, 3, false, NATIVE(0x5e282820)},
    {"sha256su1 v0.4s, v1.4s, v2.4s", 0x5e026020, In::Q, 3, false, NATIVE(0x5e026020)},
    {"pmull v0.1q, v1.1d, v2.1d", 0x0ee2e020, In::Q, 3, false, NATIVE(0x0ee2e020)},
    {"pmull2 v0.1q, v1.2d, v2.2d", 0x4ee2e020, In::Q, 3, false, NATIVE(0x4ee2e020)},
    // Advanced SIMD and further FP: conversions, rounding, pairwise, saturating integer, permutes.
    {"fcvtn v0.4h, v1.4s", 0x0e216820, In::S2, 3, false, NATIVE(0x0e216820)},
    {"fcvtl v0.2d, v1.2s", 0x0e617820, In::S2, 3, false, NATIVE(0x0e617820)},
    {"fcvtzs s0, s1", 0x5ea1b820, In::S, 3, false, NATIVE(0x5ea1b820)},
    {"fcvtzu d0, d1", 0x7ee1b820, In::D, 3, false, NATIVE(0x7ee1b820)},
    {"fcvtzs s0, s1, #7", 0x5f39fc20, In::S, 3, false, NATIVE(0x5f39fc20)},
    {"fcvtns s0, s1", 0x5e21a820, In::S, 3, false, NATIVE(0x5e21a820)},
    {"fcvtau d0, d1", 0x7e61c820, In::D, 3, false, NATIVE(0x7e61c820)},
    {"fcvtms s0, s1", 0x5e21b820, In::S, 3, false, NATIVE(0x5e21b820)},
    {"scvtf s0, s1", 0x5e21d820, In::B, 3, false, NATIVE(0x5e21d820)},
    {"ucvtf d0, d1", 0x7e61d820, In::B, 3, false, NATIVE(0x7e61d820)},
    {"scvtf s0, s1, #12", 0x5f34e420, In::B, 3, false, NATIVE(0x5f34e420)},
    {"frintn v0.2s, v1.2s", 0x0e218820, In::S2, 3, false, NATIVE(0x0e218820)},
    {"frinta d0, d1", 0x1e664020, In::D, 3, false, NATIVE(0x1e664020)},
    {"frintz s0, s1", 0x1e25c020, In::S, 3, false, NATIVE(0x1e25c020)},
    {"fabd s0, s1, s2", 0x7ea2d420, In::S, 3, false, NATIVE(0x7ea2d420)},
    {"fmla v0.2s, v1.2s, v2.2s", 0x0e22cc20, In::S2, 3, false, NATIVE(0x0e22cc20)},
    {"fmla v0.2s, v1.2s, v2.s[1]", 0x0fa21020, In::S2, 3, false, NATIVE(0x0fa21020)},
    {"faddp v0.2s, v1.2s, v2.2s", 0x2e22d420, In::S2, 3, false, NATIVE(0x2e22d420)},
    {"fmaxnmp s0, v1.2s", 0x7e30c820, In::S2, 3, false, NATIVE(0x7e30c820)},
    {"fminp v0.2s, v1.2s, v2.2s", 0x2ea2f420, In::S2, 3, false, NATIVE(0x2ea2f420)},
    {"fcmge v0.2s, v1.2s, v2.2s", 0x2e22e420, In::S2, 3, false, NATIVE(0x2e22e420)},
    {"facgt d0, d1, d2", 0x7ee2ec20, In::D, 3, false, NATIVE(0x7ee2ec20)},
    {"fcmeq s0, s1, #0.0", 0x5ea0d820, In::S, 3, false, NATIVE(0x5ea0d820)},
    {"fneg v0.2s, v1.2s", 0x2ea0f820, In::S2, 3, false, NATIVE(0x2ea0f820)},
    {"fabs d0, d1", 0x1e60c020, In::D, 3, false, NATIVE(0x1e60c020)},
    {"sqadd v0.4h, v1.4h, v2.4h", 0x0e620c20, In::B, 3, false, NATIVE(0x0e620c20)},
    {"uqsub v0.8b, v1.8b, v2.8b", 0x2e222c20, In::B, 3, false, NATIVE(0x2e222c20)},
    {"sqdmulh v0.4h, v1.4h, v2.4h", 0x0e62b420, In::B, 3, false, NATIVE(0x0e62b420)},
    {"sqrdmulh v0.2s, v1.2s, v2.2s", 0x2ea2b420, In::B, 3, false, NATIVE(0x2ea2b420)},
    {"sqrdmulh s0, s1, v2.s[1]", 0x5fa2d020, In::B, 3, false, NATIVE(0x5fa2d020)},
    {"sqshl v0.8b, v1.8b, v2.8b", 0x0e224c20, In::B, 3, false, NATIVE(0x0e224c20)},
    {"uqrshl v0.4h, v1.4h, v2.4h", 0x2e625c20, In::B, 3, false, NATIVE(0x2e625c20)},
    {"srshl d0, d1, d2", 0x5ee25420, In::B, 3, false, NATIVE(0x5ee25420)},
    {"sqshlu v0.2s, v1.2s, #5", 0x2f256420, In::B, 3, false, NATIVE(0x2f256420)},
    {"sqrshrn v0.8b, v1.8h, #3", 0x0f0d9c20, In::B, 3, false, NATIVE(0x0f0d9c20)},
    {"uqxtn v0.4h, v1.4s", 0x2e614820, In::B, 3, false, NATIVE(0x2e614820)},
    {"sqxtun s0, d1", 0x7ea12820, In::B, 3, false, NATIVE(0x7ea12820)},
    {"sqdmull v0.4s, v1.4h, v2.4h", 0x0e62d020, In::B, 3, false, NATIVE(0x0e62d020)},
    {"sqdmlal d0, s1, s2", 0x5ea29020, In::B, 3, false, NATIVE(0x5ea29020)},
    {"smull v0.8h, v1.8b, v2.8b", 0x0e22c020, In::B, 3, false, NATIVE(0x0e22c020)},
    {"pmull v0.8h, v1.8b, v2.8b", 0x0e22e020, In::B, 3, false, NATIVE(0x0e22e020)},
    {"sabd v0.4h, v1.4h, v2.4h", 0x0e627420, In::B, 3, false, NATIVE(0x0e627420)},
    {"uaba v0.8b, v1.8b, v2.8b", 0x2e227c20, In::B, 3, false, NATIVE(0x2e227c20)},
    {"urhadd v0.8b, v1.8b, v2.8b", 0x2e221420, In::B, 3, false, NATIVE(0x2e221420)},
    {"shadd v0.4h, v1.4h, v2.4h", 0x0e620420, In::B, 3, false, NATIVE(0x0e620420)},
    {"cls v0.8b, v1.8b", 0x0e204820, In::B, 3, false, NATIVE(0x0e204820)},
    {"cnt v0.8b, v1.8b", 0x0e205820, In::B, 3, false, NATIVE(0x0e205820)},
    {"rbit v0.8b, v1.8b", 0x2e605820, In::B, 3, false, NATIVE(0x2e605820)},
    {"rev16 v0.8b, v1.8b", 0x0e201820, In::B, 3, false, NATIVE(0x0e201820)},
    {"sqabs v0.4h, v1.4h", 0x0e607820, In::B, 3, false, NATIVE(0x0e607820)},
    {"sqneg d0, d1", 0x7ee07820, In::B, 3, false, NATIVE(0x7ee07820)},
    {"uadalp v0.2s, v1.4h", 0x2e606820, In::B, 3, false, NATIVE(0x2e606820)},
    {"saddlv s0, v1.4h", 0x0e703820, In::B, 3, false, NATIVE(0x0e703820)},
    {"umaxv b0, v1.8b", 0x2e30a820, In::B, 3, false, NATIVE(0x2e30a820)},
    {"addp d0, v1.2d", 0x5ef1b820, In::B, 3, false, NATIVE(0x5ef1b820)},
    {"ext v0.8b, v1.8b, v2.8b, #3", 0x2e021820, In::B, 3, false, NATIVE(0x2e021820)},
    {"tbl v0.8b, {v1.16b, v2.16b}, v3.8b", 0x0e032020, In::B, 3, false, NATIVE(0x0e032020)},
    {"tbx v0.8b, {v1.16b}, v2.8b", 0x0e021020, In::B, 3, false, NATIVE(0x0e021020)},
    {"zip1 v0.4h, v1.4h, v2.4h", 0x0e423820, In::B, 3, false, NATIVE(0x0e423820)},
    {"uzp2 v0.8b, v1.8b, v2.8b", 0x0e025820, In::B, 3, false, NATIVE(0x0e025820)},
    {"trn1 v0.2s, v1.2s, v2.2s", 0x0e822820, In::B, 3, false, NATIVE(0x0e822820)},
    {"bsl v0.8b, v1.8b, v2.8b", 0x2e621c20, In::B, 3, false, NATIVE(0x2e621c20)},
    {"bif v0.8b, v1.8b, v2.8b", 0x2ee21c20, In::B, 3, false, NATIVE(0x2ee21c20)},
    {"usra d0, d1, #9", 0x7f771420, In::B, 3, false, NATIVE(0x7f771420)},
    {"sri v0.4h, v1.4h, #3", 0x2f1d4420, In::B, 3, false, NATIVE(0x2f1d4420)},
    {"sli d0, d1, #17", 0x7f515420, In::B, 3, false, NATIVE(0x7f515420)},
    {"ushll v0.4s, v1.4h, #2", 0x2f12a420, In::B, 3, false, NATIVE(0x2f12a420)},
    {"shrn v0.8b, v1.8h, #4", 0x0f0c8420, In::B, 3, false, NATIVE(0x0f0c8420)},
    {"cmtst v0.4h, v1.4h, v2.4h", 0x0e628c20, In::B, 3, false, NATIVE(0x0e628c20)},
    {"cmhs d0, d1, d2", 0x7ee23c20, In::B, 3, false, NATIVE(0x7ee23c20)},
    {"mla v0.4h, v1.4h, v2.h[3]", 0x2f720020, In::B, 3, false, NATIVE(0x2f720020)},
    {"mls v0.2s, v1.2s, v2.2s", 0x2ea29420, In::B, 3, false, NATIVE(0x2ea29420)},
    {"mul v0.8b, v1.8b, v2.8b", 0x0e229c20, In::B, 3, false, NATIVE(0x0e229c20)},
    {"dup v0.4h, v1.h[2]", 0x0e0a0420, In::B, 3, false, NATIVE(0x0e0a0420)},
    {"ins v0.s[1], v1.s[0]", 0x6e0c0420, In::B, 3, false, NATIVE(0x6e0c0420)},
    {"movi v0.2s, #0x4d, msl #16", 0x0f02d5a0, In::B, 3, false, NATIVE(0x0f02d5a0)},
    {"mvni v0.4h, #0x12, lsl #8", 0x2f00a640, In::B, 3, false, NATIVE(0x2f00a640)},
    {"fmov v0.2s, #-1.25", 0x0f07f680, In::S2, 3, false, NATIVE(0x0f07f680)},
    {"frecpx s0, s1", 0x5ea1f820, In::S, 3, false, NATIVE(0x5ea1f820)},
};

// FPCR fields the Switch's CPU has: AHP (26), DN (25), FZ (24), RMode (23-22). FZ16 is left 0:
// the A57 has no half-precision arithmetic.
u32 RandomFpcr(std::mt19937_64& r) {
    return static_cast<u32>(r() & (0x7u << 24)) | static_cast<u32>((r() & 3) << 22);
}

// Random value of a float format, biased towards the interesting classes.
u64 RandomFloat(std::mt19937_64& r, unsigned bits) {
    const unsigned eb = bits == 16 ? 5 : bits == 32 ? 8 : 11, fb = bits - 1 - eb;
    const u64 sign = (r() & 1) << (bits - 1), emax = (u64{1} << eb) - 1, fmask = (u64{1} << fb) - 1;
    u64 e, f = r() & fmask;
    switch (r() % 10) {
    case 0: e = 0; break;                                  // zero / subnormal
    case 1: e = emax; f = (r() & 1) ? 0 : f; break;        // inf / NaN (quiet or signalling)
    case 2: e = 1 + r() % 3; break;                        // near the subnormal boundary
    case 3: e = emax - 1 - r() % 3; break;                 // near overflow
    case 4: f &= ~u64{0} << (fb > 4 ? fb - 4 : 0); e = (emax >> 1) + r() % 5 - 2; break; // short mantissas near 1
    case 5: e = 0; f = r() & 0xF; break;                   // tiny subnormals
    default: e = r() & emax; break;
    }
    return sign | (e << fb) | f;
}

u64 Pack(In in, std::mt19937_64& r) {
    switch (in) {
    case In::H: return RandomFloat(r, 16);
    case In::S: return RandomFloat(r, 32);
    case In::D: return RandomFloat(r, 64);
    case In::S2: return RandomFloat(r, 32) | (RandomFloat(r, 32) << 32);
    case In::Q: return r();
    case In::B: {
        static const u8 edge[] = {0x00, 0x01, 0x7F, 0x80, 0x81, 0xFE, 0xFF};
        u64 v = r();
        for (int k = 0; k < 8; ++k)
            if (r() % 3 == 0) v = (v & ~(u64{0xFF} << (8 * k))) | (u64{edge[r() % 7]} << (8 * k));
        return v;
    }
    case In::U2: {
        auto u = [&]() -> u64 { return (r() & 3) ? (r() & 0xFFFFFFFFull) : ((r() & 1) ? 0xFFFFFFFFull >> (r() % 32) : u64{1} << (r() % 32)); };
        return u() | (u() << 32);
    }
    }
    return 0;
}

struct Nexus {
    FlatMemory mem{0x1000, 0x1000};
    cpu::Interpreter cpu{mem};
    Nexus() { cpu.features.fp16 = false; } // Cortex-A57: no half-precision arithmetic
    Out Run(u32 word, const u64* in, u32 fpcr) {
        mem.WriteValue<u32>(0x1000, word);
        auto& s = cpu.state();
        s.pc = 0x1000;
        for (int k = 0; k < 3; ++k) { s.vreg[k + 1][0] = in[2 * k]; s.vreg[k + 1][1] = in[2 * k + 1]; }
        s.vreg[0][0] = in[6]; s.vreg[0][1] = in[7];
        s.fpcr = fpcr;
        s.fpsr = 0;
        const auto h = cpu.Step();
        Out o;
        if (h.reason != cpu::Halt::None) { o.fpsr = 0xFFFFFFFF; return o; } // cannot match hardware
        o.lo = s.vreg[0][0];
        o.hi = s.vreg[0][1];
        o.fpsr = s.fpsr;
        return o;
    }
};

constexpr u32 kFpsrCompare = 0x0800009F; // QC, IDC, IXC, UFC, OFC, DZC, IOC

} // namespace

int main(int argc, char** argv) {
    const long per_case = argc > 1 ? std::atol(argv[1]) : 200000;
    const u64 seed = argc > 2 ? std::strtoull(argv[2], nullptr, 10) : 1;
    std::mt19937_64 rng(seed);
    Nexus nx;
    long total = 0, total_bad = 0;
    for (const Case& k : kCases) {
        long n = 0, bad = 0;
        auto one = [&](u64 a, u64 b, u64 c, u32 fpcr) {
            // 64-bit operands (upper halves zero, destination all ones) unless the case is 128-bit
            u64 in[8] = {a, 0, b, 0, c, 0, ~u64{0}, ~u64{0}};
            if (k.in == In::Q) for (u64& x : in) x = rng();
            const Out hw = k.native(in, fpcr);
            const Out me = nx.Run(k.word, in, fpcr);
            ++n;
            if (hw.lo != me.lo || hw.hi != me.hi || (hw.fpsr & kFpsrCompare) != (me.fpsr & kFpsrCompare)) {
                if (++bad <= 6)
                    std::printf("MISMATCH %-28s in %016llx:%016llx %016llx:%016llx %016llx:%016llx d %016llx:%016llx fpcr %08x | hw %016llx:%016llx fpsr %08x | nexus %016llx:%016llx fpsr %08x\n",
                                k.name, (unsigned long long)in[1], (unsigned long long)in[0], (unsigned long long)in[3], (unsigned long long)in[2],
                                (unsigned long long)in[5], (unsigned long long)in[4], (unsigned long long)in[7], (unsigned long long)in[6], fpcr,
                                (unsigned long long)hw.hi, (unsigned long long)hw.lo, hw.fpsr & kFpsrCompare,
                                (unsigned long long)me.hi, (unsigned long long)me.lo, me.fpsr & kFpsrCompare);
            }
        };
        if (k.estimate) {
            // Every sign x exponent x top 9 fraction bits (the bits the estimate tables read), with
            // the low fraction bits zero and random, under the default FPCR and with FZ set.
            const unsigned bits = k.in == In::S ? 32 : 64, eb = bits == 32 ? 8 : 11, fb = bits - 1 - eb;
            for (u64 sign = 0; sign < 2; ++sign)
                for (u64 e = 0; e < (u64{1} << eb); e += (bits == 64 ? 3 : 1))
                    for (u64 top = 0; top < 512; ++top)
                        for (u32 fpcr : {0u, 1u << 24}) {
                            const u64 base = (sign << (bits - 1)) | (e << fb) | (top << (fb - 9));
                            one(base, 0, 0, fpcr);
                            one(base | (rng() & ((u64{1} << (fb - 9)) - 1)), 0, 0, fpcr);
                        }
        }
        if (k.in == In::U2) // URECPE/URSQRTE read the top 9 bits: all of them, both lanes
            for (u64 top = 0; top < 512; ++top) {
                const u64 lane = (top << 23) | (rng() & 0x7FFFFF);
                one(lane | ((top << 23) << 32), 0, 0, 0);
            }
        for (long i = 0; i < per_case; ++i) one(Pack(k.in, rng), Pack(k.in, rng), Pack(k.in, rng), RandomFpcr(rng));
        std::printf("%-28s %9ld checked, %ld mismatches\n", k.name, n, bad);
        total += n;
        total_bad += bad;
    }
    std::printf("hardware vs NEXUS: %ld executions, %ld mismatches\n", total, total_bad);
    return total_bad ? 1 : 0;
}
