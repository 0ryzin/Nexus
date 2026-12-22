// SPDX-License-Identifier: GPL-3.0-or-later
// Tests for the NEXUS AArch64 decoder and reference interpreter.
//  - instruction words come from LLVM's assembler (tests/encodings.inc), not from NEXUS code;
//  - expected results are computed here with host arithmetic, written independently of the
//    interpreter (compiler builtins and plain C++), over edge-case and random operands.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <random>
#include <set>
#include <string>
#include <vector>

#include "cpu/a64_interp.h"

using namespace nexus;
using namespace nexus::cpu;

namespace {
int g_fail = 0, g_checks = 0;
#define CHECK(cond, ...)                                  \
    do {                                                  \
        ++g_checks;                                       \
        if (!(cond)) {                                    \
            ++g_fail;                                     \
            std::printf("FAIL %s:%d  ", __FILE__, __LINE__); \
            std::printf(__VA_ARGS__);                     \
            std::printf("\n");                            \
        }                                                 \
    } while (0)

#include "kinds.inc"
struct EncCase { const char* asm_; u32 word; Kind kind; int bits; u64 p1; int p2; };
struct ProgCase { const char* name; std::vector<u32> words; };
#include "encodings.inc"

constexpr u64 kBase = 0x1000;

const ProgCase& Prog(const char* name) {
    for (const auto& p : kProgs) if (std::strcmp(p.name, name) == 0) return p;
    std::printf("missing program %s\n", name);
    std::exit(2);
}

// A machine with memory [0x1000, 0x5000), the program at 0x1000, data at 0x2000.
struct Machine {
    FlatMemory mem{kBase, 0x4000};
    Interpreter cpu{mem};
    void Load(const std::vector<u32>& w, u64 at = kBase) {
        for (size_t i = 0; i < w.size(); ++i) mem.WriteValue<u32>(at + 4 * i, w[i]);
        cpu.state().pc = at;
    }
    u64 Mem64(u64 a) { u64 v = 0; mem.ReadValue(a, v); return v; }
};

u64 M(int bits) { return bits == 64 ? ~0ull : 0xFFFFFFFFull; }
u64 Rotr(u64 v, unsigned r, int bits) { r %= bits; v &= M(bits); return r ? ((v >> r) | (v << (bits - r))) & M(bits) : v; }
u64 RotrN(u64 v, unsigned r, unsigned n) { r %= n; v &= n >= 64 ? ~0ull : ((1ull << n) - 1); return r ? ((v >> r) | (v << (n - r))) & (n >= 64 ? ~0ull : ((1ull << n) - 1)) : v; }
i64 Sx(u64 v, int bits) { return bits == 64 ? (i64)v : (i64)(i32)(u32)v; }
u64 Ones(int n) { return n >= 64 ? ~0ull : (1ull << n) - 1; }
u64 Rbit(u64 v, int bits) { u64 r = 0; for (int i = 0; i < bits; ++i) r |= ((v >> i) & 1) << (bits - 1 - i); return r; }

struct Expect { u64 x0; bool flags = false; bool n = 0, z = 0, c = 0, v = 0; };

// the condition codes in the order of the assembler list: eq ne cs cc mi pl vs vc hi ls ge lt gt le
bool Cond(int ci, bool n, bool z, bool c, bool v) {
    switch (ci) {
    case 0: return z; case 1: return !z; case 2: return c; case 3: return !c; case 4: return n; case 5: return !n;
    case 6: return v; case 7: return !v; case 8: return c && !z; case 9: return !c || z; case 10: return n == v;
    case 11: return n != v; case 12: return !z && n == v; default: return z || n != v;
    }
}

Expect Flags(u64 r, bool c, bool v, int bits) { return {r & M(bits), true, bool((r >> (bits - 1)) & 1), (r & M(bits)) == 0, c, v}; }

Expect Compute(const EncCase& e, u64 a, u64 b, u64 d, u64 old0, bool cin, bool fn, bool fz, bool fc, bool fv) {
    const int bits = e.bits;
    const u64 mask = M(bits);
    a &= mask; b &= mask;
    auto addf = [&](u64 x, u64 y, bool ci) {
        // the classic formulas: carry from the comparison of the result with an operand, signed
        // overflow from the sign bits (operands equal in sign, result different)
        x &= mask; y &= mask;
        const u64 r = (x + y + ci) & mask;
        const bool c = ci ? r <= x : r < x;
        const bool v = ((~(x ^ y) & (x ^ r)) >> (bits - 1)) & 1;
        return Flags(r, c, v, bits);
    };
    auto subf = [&](u64 x, u64 y, bool ci) { return addf(x, ~y & mask, ci); }; // x - y - !ci
    auto shift = [&](u64 v, int kind, unsigned amt) -> u64 {
        v &= mask;
        switch (kind) { case 0: return (v << amt) & mask; case 1: return v >> amt;
        case 2: return (u64)(Sx(v, bits) >> amt) & mask; default: return Rotr(v, amt, bits); }
    };
    auto ext = [&](u64 v, int opt, int sh) -> u64 {
        switch (opt) { case 0: v &= 0xFF; break; case 1: v &= 0xFFFF; break; case 2: v &= 0xFFFFFFFFull; break;
        case 4: v = (u64)(i64)(i8)v; break; case 5: v = (u64)(i64)(i16)v; break; case 6: v = (u64)(i64)(i32)v; break; default: break; }
        return (v << sh) & mask;
    };
    Expect r{};
    const unsigned p1 = (unsigned)e.p1;
    switch (e.kind) {
    case K_ADD: r.x0 = (a + b) & mask; break;
    case K_SUB: r.x0 = (a - b) & mask; break;
    case K_ADDS: r = addf(a, b, false); break;
    case K_SUBS: r = subf(a, b, true); break;
    case K_AND: r.x0 = a & b; break;
    case K_ORR: r.x0 = a | b; break;
    case K_EOR: r.x0 = a ^ b; break;
    case K_BIC: r.x0 = a & ~b & mask; break;
    case K_ORN: r.x0 = (a | ~b) & mask; break;
    case K_EON: r.x0 = ~(a ^ b) & mask; break;
    case K_ANDS: r = Flags(a & b, false, false, bits); break;
    case K_BICS: r = Flags(a & ~b & mask, false, false, bits); break;
    case K_ADC: r.x0 = (a + b + cin) & mask; break;
    case K_SBC: r.x0 = (a + (~b & mask) + cin) & mask; break;
    case K_ADCS: r = addf(a, b, cin); break;
    case K_SBCS: r = subf(a, b, cin); break;
    case K_LSLV: r.x0 = shift(a, 0, b % bits); break;
    case K_LSRV: r.x0 = shift(a, 1, b % bits); break;
    case K_ASRV: r.x0 = shift(a, 2, b % bits); break;
    case K_RORV: r.x0 = shift(a, 3, b % bits); break;
    case K_UDIV: r.x0 = b == 0 ? 0 : a / b; break;
    case K_SDIV: {
        const i64 sa = Sx(a, bits), sb = Sx(b, bits);
        if (sb == 0) r.x0 = 0;
        else if (sb == -1) r.x0 = (0 - (u64)sa) & mask; // includes the INT_MIN / -1 wrap-around
        else r.x0 = (u64)(sa / sb) & mask;
        break;
    }
    case K_MUL: r.x0 = (a * b) & mask; break;
    case K_MNEG: r.x0 = (0 - a * b) & mask; break;
    case K_CLZ: { int n = 0; while (n < bits && !((a >> (bits - 1 - n)) & 1)) ++n; r.x0 = n; break; }
    case K_CLS: { int n = 0; const bool s = (a >> (bits - 1)) & 1; while (n < bits - 1 && (((a >> (bits - 2 - n)) & 1) == s)) ++n; r.x0 = n; break; }
    case K_RBIT: r.x0 = Rbit(a, bits); break;
    case K_REV: { u64 o = 0; for (int i = 0; i < bits / 8; ++i) o |= ((a >> (8 * i)) & 0xFF) << (bits - 8 - 8 * i); r.x0 = o; break; }
    case K_REV16: { u64 o = 0; for (int i = 0; i < bits / 16; ++i) { u64 h = (a >> (16 * i)) & 0xFFFF; o |= (((h & 0xFF) << 8) | (h >> 8)) << (16 * i); } r.x0 = o; break; }
    case K_REV32: { u64 o = 0; for (int w = 0; w < 2; ++w) { u32 x = (u32)(a >> (32 * w)); u32 y = 0; for (int i = 0; i < 4; ++i) y |= ((x >> (8 * i)) & 0xFF) << (24 - 8 * i); o |= (u64)y << (32 * w); } r.x0 = o; break; }
    case K_ADD_LSL: r.x0 = (a + shift(b, 0, p1)) & mask; break;
    case K_ADD_LSR: r.x0 = (a + shift(b, 1, p1)) & mask; break;
    case K_ADD_ASR: r.x0 = (a + shift(b, 2, p1)) & mask; break;
    case K_SUBS_LSL: r = subf(a, shift(b, 0, p1), true); break;
    case K_SUBS_LSR: r = subf(a, shift(b, 1, p1), true); break;
    case K_SUBS_ASR: r = subf(a, shift(b, 2, p1), true); break;
    case K_ORR_LSL: r.x0 = a | shift(b, 0, p1); break;
    case K_ORR_LSR: r.x0 = a | shift(b, 1, p1); break;
    case K_ORR_ASR: r.x0 = a | shift(b, 2, p1); break;
    case K_ORR_ROR: r.x0 = a | shift(b, 3, p1); break;
    case K_BIC_LSL: r.x0 = a & ~shift(b, 0, p1) & mask; break;
    case K_BIC_LSR: r.x0 = a & ~shift(b, 1, p1) & mask; break;
    case K_BIC_ASR: r.x0 = a & ~shift(b, 2, p1) & mask; break;
    case K_BIC_ROR: r.x0 = a & ~shift(b, 3, p1) & mask; break;
    case K_UBFX: r.x0 = (a >> p1) & Ones(e.p2); break;
    case K_SBFX: { u64 f = (a >> p1) & Ones(e.p2); const bool s = (f >> (e.p2 - 1)) & 1; r.x0 = (s ? f | ~Ones(e.p2) : f) & mask; break; }
    case K_BFXIL: r.x0 = (old0 & ~Ones(e.p2) & mask) | ((a >> p1) & Ones(e.p2)); break;
    case K_BFI: r.x0 = (old0 & ~(Ones(e.p2) << p1) & mask) | ((a & Ones(e.p2)) << p1); break;
    case K_UBFIZ: r.x0 = ((a & Ones(e.p2)) << p1) & mask; break;
    case K_SBFIZ: { u64 f = a & Ones(e.p2); const bool s = (f >> (e.p2 - 1)) & 1; if (s) f |= ~Ones(e.p2); r.x0 = (f << p1) & mask; break; }
    case K_LSL_IMM: r.x0 = shift(a, 0, p1); break;
    case K_LSR_IMM: r.x0 = shift(a, 1, p1); break;
    case K_ASR_IMM: r.x0 = shift(a, 2, p1); break;
    case K_ROR_IMM: r.x0 = shift(a, 3, p1); break;
    case K_EXTR: r.x0 = ((b >> p1) | (a << (bits - p1))) & mask; break; // concatenation a:b, taken from bit p1
    case K_CSEL: r.x0 = Cond((int)e.p1, fn, fz, fc, fv) ? a : b; break;
    case K_CSINC: r.x0 = Cond((int)e.p1, fn, fz, fc, fv) ? a : (b + 1) & mask; break;
    case K_CSINV: r.x0 = Cond((int)e.p1, fn, fz, fc, fv) ? a : ~b & mask; break;
    case K_CSNEG: r.x0 = Cond((int)e.p1, fn, fz, fc, fv) ? a : (0 - b) & mask; break;
    case K_CCMP: case K_CCMP_IMM: case K_CCMN: {
        const unsigned nz = e.kind == K_CCMP ? 5 : (e.kind == K_CCMN ? 10 : 3);
        r.x0 = old0;
        if (Cond((int)e.p1, fn, fz, fc, fv)) {
            const u64 y = e.kind == K_CCMP_IMM ? (u64)e.p2 : b;
            Expect f = e.kind == K_CCMN ? addf(a, y, false) : subf(a, y, true);
            r.flags = true; r.n = f.n; r.z = f.z; r.c = f.c; r.v = f.v;
        } else { r.flags = true; r.n = nz & 8; r.z = nz & 4; r.c = nz & 2; r.v = nz & 1; }
        return r;
    }
    case K_ADD_IMM: r.x0 = (a + e.p1) & mask; break;
    case K_SUBS_IMM: r = subf(a, e.p1, true); break;
    case K_ADD_EXT: r.x0 = (a + ext(b, (int)e.p1, e.p2)) & mask; break;
    case K_SUBS_EXT: r = subf(a, ext(b, (int)e.p1, e.p2), true); break;
    case K_SXTB64: r.x0 = (u64)(i64)(i8)a; break;
    case K_SXTH64: r.x0 = (u64)(i64)(i16)a; break;
    case K_SXTW64: r.x0 = (u64)(i64)(i32)a; break;
    case K_SXTB32: r.x0 = (u32)(i32)(i8)a; break;
    case K_SXTH32: r.x0 = (u32)(i32)(i16)a; break;
    case K_UXTB32: r.x0 = a & 0xFF; break;
    case K_UXTH32: r.x0 = a & 0xFFFF; break;
    case K_SMULL: r.x0 = (u64)((i64)(i32)a * (i64)(i32)b); break;
    case K_UMULL: r.x0 = (a & 0xFFFFFFFFull) * (b & 0xFFFFFFFFull); break;
    case K_SMNEGL: r.x0 = (u64)(-((i64)(i32)a * (i64)(i32)b)); break;
    case K_UMNEGL: r.x0 = (u64)(0 - (a & 0xFFFFFFFFull) * (b & 0xFFFFFFFFull)); break;
    case K_SMULH: r.x0 = (u64)(((__int128)(i64)a * (__int128)(i64)b) >> 64); break;
    case K_UMULH: r.x0 = (u64)(((unsigned __int128)a * b) >> 64); break;
    case K_MADD: r.x0 = (d + a * b) & mask; break;
    case K_MSUB: r.x0 = (d - a * b) & mask; break;
    case K_SMADDL: r.x0 = d + (u64)((i64)(i32)a * (i64)(i32)b); break;
    case K_SMSUBL: r.x0 = d - (u64)((i64)(i32)a * (i64)(i32)b); break;
    case K_UMADDL: r.x0 = d + (a & 0xFFFFFFFFull) * (b & 0xFFFFFFFFull); break;
    case K_UMSUBL: r.x0 = d - (a & 0xFFFFFFFFull) * (b & 0xFFFFFFFFull); break;
    case K_MOVZ: r.x0 = (e.p1 << e.p2) & mask; break;
    case K_MOVN: r.x0 = ~(e.p1 << e.p2) & mask; break;
    case K_MOVK: r.x0 = (old0 & ~(0xFFFFull << e.p2) & mask) | (e.p1 << e.p2); break;
    case K_ANDI: r.x0 = a & e.p1; break;
    case K_ORRI: r.x0 = a | e.p1; break;
    case K_EORI: r.x0 = a ^ e.p1; break;
    case K_ANDSI: r = Flags(a & e.p1, false, false, bits); break;
    }
    return r;
}

void TestAlu() {
    std::mt19937_64 rng(12345);
    const u64 edge[] = {0, 1, 2, 0x7fffffff, 0x80000000ull, 0xffffffffull, 0x7fffffffffffffffull, 0x8000000000000000ull, ~0ull,
                        0x00000000ffff0000ull, 0x0123456789abcdefull};
    std::vector<u64> vals(std::begin(edge), std::end(edge));
    for (int i = 0; i < 24; ++i) vals.push_back(rng());
    const int ncond = 14;
    long cases = 0;
    for (const auto& e : kEncCases) {
        for (size_t ia = 0; ia < vals.size(); ia += (e.kind >= K_CSEL && e.kind <= K_CSNEG) || e.kind == K_CCMP ? 3 : 1) {
            for (size_t ib = 0; ib < vals.size(); ib += (e.kind >= K_CSEL && e.kind <= K_CSNEG) ? 4 : 2) {
                for (int fl = 0; fl < 16; fl += (e.kind == K_ADC || e.kind == K_SBC || e.kind == K_ADCS || e.kind == K_SBCS || (e.kind >= K_CSEL && e.kind <= K_CSNEG) || e.kind == K_CCMP || e.kind == K_CCMN || e.kind == K_CCMP_IMM) ? 5 : 16) {
                    Machine m;
                    m.Load({e.word, 0xd4000001u}); // the instruction, then SVC #0
                    auto& s = m.cpu.state();
                    s.x[1] = vals[ia]; s.x[2] = vals[ib]; s.x[3] = vals[(ia + ib + 3) % vals.size()];
                    s.x[0] = vals[(ia * 7 + ib * 3 + 1) % vals.size()];
                    s.n = fl & 8; s.z = fl & 4; s.c = fl & 2; s.v = fl & 1;
                    const u64 old0 = s.x[0];
                    const auto h = m.cpu.Run(5);
                    ++cases;
                    CHECK(h.reason == Halt::Svc, "%s: stopped with reason %d (%s)", e.asm_, (int)h.reason, h.what);
                    const Expect x = Compute(e, vals[ia], vals[ib], s.x[3], old0, fl & 2, fl & 8, fl & 4, fl & 2, fl & 1);
                    const bool is_cc = e.kind == K_CCMP || e.kind == K_CCMN || e.kind == K_CCMP_IMM;
                    if (!is_cc) CHECK(s.x[0] == x.x0, "%s a=%llx b=%llx flags=%x: got %llx want %llx", e.asm_, (unsigned long long)vals[ia], (unsigned long long)vals[ib], fl, (unsigned long long)s.x[0], (unsigned long long)x.x0);
                    if (x.flags) CHECK(s.n == x.n && s.z == x.z && s.c == x.c && s.v == x.v, "%s a=%llx b=%llx in-flags=%x: NZCV got %d%d%d%d want %d%d%d%d", e.asm_, (unsigned long long)vals[ia], (unsigned long long)vals[ib], fl, s.n, s.z, s.c, s.v, x.n, x.z, x.c, x.v);
                    else CHECK(s.n == bool(fl & 8) && s.z == bool(fl & 4) && s.c == bool(fl & 2) && s.v == bool(fl & 1), "%s changed the flags", e.asm_);
                }
            }
        }
    }
    (void)ncond;
    std::printf("alu: %zu encodings, %ld executions\n", sizeof(kEncCases) / sizeof(kEncCases[0]), cases);
}

// every valid 64-bit logical-immediate pattern decodes to a run of ones rotated and replicated, and
// no two encodings give the same value; the number of valid encodings is the known 5334.
void TestBitmaskImmediates() {
    std::set<u64> seen;
    int valid = 0;
    for (int n = 0; n < 2; ++n)
        for (int immr = 0; immr < 64; ++immr)
            for (int imms = 0; imms < 64; ++imms) {
                u64 w, t;
                if (!DecodeBitMasks(n, imms, immr, true, 64, w, t)) continue;
                ++valid;
                CHECK(w != 0 && w != ~0ull, "N=%d immr=%d imms=%d gives %llx", n, immr, imms, (unsigned long long)w);
                // a bitmask immediate is periodic with a power-of-two period and, within one period, a rotated run of ones
                unsigned period = 64;
                for (unsigned p = 2; p < 64; p *= 2) if (w == (((w & Ones(p)) * (~0ull / Ones(p)))) ) { period = p; break; }
                const u64 el = w & Ones(period);
                const int pop = __builtin_popcountll(el);
                bool run = false;
                for (unsigned r = 0; r < period; ++r) if (RotrN(el, r, period) == Ones(pop)) run = true;
                CHECK(run, "N=%d immr=%d imms=%d: %llx is not a rotated run", n, immr, imms, (unsigned long long)w);
                seen.insert(w);
            }
    CHECK(valid == 7680, "valid 64-bit bitmask encodings: %d (want 7680: 5334 distinct values)", valid);
    CHECK((int)seen.size() == 5334, "distinct values: %zu (want 5334)", seen.size());
    std::printf("bitmask immediates: %d encodings, %zu distinct values\n", valid, seen.size());
}

void Svc(const char* prog, Machine& m, u32 imm, u64 steps = 10000) {
    m.Load(Prog(prog).words);
    const auto h = m.cpu.Run(steps);
    CHECK(h.reason == Halt::Svc && h.imm == imm, "%s: reason %d imm %u at pc %llx (%s) addr %llx", prog, (int)h.reason, h.imm, (unsigned long long)m.cpu.state().pc, h.what, (unsigned long long)h.addr);
}


// ---- Cryptography Extension: known-answer tests (FIPS-197 C.1, FIPS 180 "abc") ----
// Expected outputs are the published values; everything the guest program needs (round keys, SHA
// constants) is computed here independently of NEXUS's crypto code, so a mistake anywhere shows up
// as a wrong ciphertext or digest.
static u64 IRoot(unsigned __int128 v, int k) { // floor(v^(1/k)) for k = 2 or 3
    u64 lo = 0, hi = u64{1} << (k == 2 ? 63 : 43);
    while (lo < hi) {
        const u64 mid = lo + (hi - lo + 1) / 2;
        unsigned __int128 p = mid;
        for (int i = 1; i < k; ++i) p *= mid;
        if (p <= v) lo = mid; else hi = mid - 1;
    }
    return lo;
}
static void TestFp16Gate() {
    // Default features model the Switch's Cortex-A57: no FEAT_FP16. Half-precision arithmetic and
    // integer/immediate forms are undefined there; FCVT to/from half is base Armv8 and executes.
    struct W { u32 word; const char* name; bool base; };
    const W ws[] = {{0x1ee22820, "fadd h0, h1, h2", false}, {0x1ee20020, "scvtf h0, w1", false},
                    {0x1ef80020, "fcvtzs w0, h1", false}, {0x1ee60020, "fmov w0, h1", false},
                    {0x1eee1000, "fmov h0, #1.0", false}, {0x1e23c020, "fcvt h0, s1", true},
                    {0x1ee2c020, "fcvt d0, h1", true}};
    for (const W& x : ws) {
        for (bool fp16 : {false, true}) {
            Machine m;
            m.cpu.features.fp16 = fp16;
            m.Load({x.word});
            const auto h = m.cpu.Step();
            const bool runs = h.reason == Halt::None;
            CHECK(runs == (x.base || fp16), "%s with fp16=%d: reason %d", x.name, (int)fp16, (int)h.reason);
            if (!runs) CHECK(h.reason == Halt::Undefined, "%s: undefined, as on the A57", x.name);
        }
    }
}

static void TestCrypto() {
    std::vector<unsigned> primes;
    for (unsigned n = 2; primes.size() < 64; ++n) {
        bool pr = true;
        for (unsigned d : primes) if (n % d == 0) { pr = false; break; }
        if (pr) primes.push_back(n);
    }
    u8 block[64] = {'a', 'b', 'c', 0x80}; // "abc" padded; the last byte is the length, 24 bits
    block[63] = 24;
    {   // SHA-256: H0 = frac(sqrt(p)), K = frac(cbrt(p)), first 32 bits
        Machine m;
        for (int i = 0; i < 8; ++i) m.mem.WriteValue<u32>(0x2000 + 4 * i, static_cast<u32>(IRoot(static_cast<unsigned __int128>(primes[i]) << 64, 2)));
        for (int i = 0; i < 64; ++i) m.mem.WriteValue<u32>(0x2200 + 4 * i, static_cast<u32>(IRoot(static_cast<unsigned __int128>(primes[i]) << 96, 3)));
        for (int i = 0; i < 64; ++i) m.mem.WriteValue<u8>(0x2100 + i, block[i]);
        m.cpu.state().x[1] = 0x2000; m.cpu.state().x[2] = 0x2100; m.cpu.state().x[3] = 0x2200;
        Svc("crypto_sha256", m, 21);
        const u32 want[8] = {0xba7816bf, 0x8f01cfea, 0x414140de, 0x5dae2223, 0xb00361a3, 0x96177a9c, 0xb410ff61, 0xf20015ad};
        for (int i = 0; i < 8; ++i) { u32 v = 0; m.mem.ReadValue(0x2000 + 4 * i, v); CHECK(v == want[i], "sha256(abc) word %d: %08x vs %08x", i, v, want[i]); }
    }
    {   // SHA-1
        Machine m;
        const u32 h0[5] = {0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476, 0xc3d2e1f0};
        const u32 k[4] = {0x5a827999, 0x6ed9eba1, 0x8f1bbcdc, 0xca62c1d6};
        for (int i = 0; i < 5; ++i) m.mem.WriteValue<u32>(0x2000 + 4 * i, h0[i]);
        for (int i = 0; i < 4; ++i) m.mem.WriteValue<u32>(0x2200 + 4 * i, k[i]);
        for (int i = 0; i < 64; ++i) m.mem.WriteValue<u8>(0x2100 + i, block[i]);
        m.cpu.state().x[1] = 0x2000; m.cpu.state().x[2] = 0x2100; m.cpu.state().x[3] = 0x2200;
        Svc("crypto_sha1", m, 22);
        const u32 want[5] = {0xa9993e36, 0x4706816a, 0xba3e2571, 0x7850c26c, 0x9cd0d89d};
        for (int i = 0; i < 5; ++i) { u32 v = 0; m.mem.ReadValue(0x2000 + 4 * i, v); CHECK(v == want[i], "sha1(abc) word %d: %08x vs %08x", i, v, want[i]); }
    }
    {   // AES-128, FIPS-197 Appendix C.1: key 00..0f, plaintext 00112233..ff -> 69c4e0d8...
        u8 sbox[256];
        for (int x = 0; x < 256; ++x) {
            auto mul = [](u8 a, u8 b) { u8 r = 0; while (b) { if (b & 1) r ^= a; a = static_cast<u8>((a << 1) ^ ((a & 0x80) ? 0x1B : 0)); b >>= 1; } return r; };
            u8 inv = 0;
            for (int y = 1; x && y < 256; ++y) if (mul(static_cast<u8>(x), static_cast<u8>(y)) == 1) { inv = static_cast<u8>(y); break; }
            u8 r = 0x63;
            for (int bit = 0; bit < 8; ++bit) {
                const int v = ((inv >> bit) ^ (inv >> ((bit + 4) % 8)) ^ (inv >> ((bit + 5) % 8)) ^ (inv >> ((bit + 6) % 8)) ^ (inv >> ((bit + 7) % 8))) & 1;
                r ^= static_cast<u8>(v << bit);
            }
            sbox[x] = r;
        }
        CHECK(sbox[0] == 0x63 && sbox[0x53] == 0xed, "test's own S-box (FIPS-197 5.1.1 example: S(53) = ed)");
        u8 key[176];
        for (int i = 0; i < 16; ++i) key[i] = static_cast<u8>(i);
        u8 rcon = 1;
        for (int i = 16; i < 176; i += 4) {
            u8 t[4] = {key[i - 4], key[i - 3], key[i - 2], key[i - 1]};
            if (i % 16 == 0) {
                const u8 t0 = t[0];
                t[0] = static_cast<u8>(sbox[t[1]] ^ rcon); t[1] = sbox[t[2]]; t[2] = sbox[t[3]]; t[3] = sbox[t0];
                rcon = static_cast<u8>((rcon << 1) ^ ((rcon & 0x80) ? 0x1B : 0));
            }
            for (int j = 0; j < 4; ++j) key[i + j] = static_cast<u8>(key[i - 16 + j] ^ t[j]);
        }
        Machine m;
        for (int i = 0; i < 176; ++i) m.mem.WriteValue<u8>(0x2000 + i, key[i]);
        for (int i = 0; i < 16; ++i) m.mem.WriteValue<u8>(0x2400 + i, static_cast<u8>(i * 0x11));
        m.cpu.state().x[9] = 0x2400;
        Svc("crypto_aes128", m, 20);
        const u8 want[16] = {0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30, 0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a};
        auto& v = m.cpu.state().vreg;
        bool enc = true, dec = true;
        for (int i = 0; i < 16; ++i) {
            enc &= static_cast<u8>(v[0][i / 8] >> (8 * (i % 8))) == want[i];
            dec &= static_cast<u8>(v[1][i / 8] >> (8 * (i % 8))) == static_cast<u8>(i * 0x11);
        }
        CHECK(enc, "AES-128 FIPS-197 C.1 ciphertext: %016llx %016llx", (unsigned long long)v[0][0], (unsigned long long)v[0][1]);
        CHECK(dec, "AESD/AESIMC decrypt back to the plaintext: %016llx %016llx", (unsigned long long)v[1][0], (unsigned long long)v[1][1]);
    }
}

void TestPrograms() {
    {   Machine m; Svc("sum_loop", m, 7);
        CHECK(m.cpu.state().x[0] == 55 && m.cpu.state().x[1] == 0, "sum 1..10 = %llu", (unsigned long long)m.cpu.state().x[0]);
        CHECK(m.cpu.instructions() == 2 + 30 + 1, "instruction count %llu", (unsigned long long)m.cpu.instructions()); }
    {   Machine m; Svc("call_ret", m, 1);
        CHECK(m.cpu.state().x[0] == 12, "bl/ret: %llu", (unsigned long long)m.cpu.state().x[0]);
        CHECK(m.cpu.state().x[30] == kBase + 12, "link register (the second bl) %llx", (unsigned long long)m.cpu.state().x[30]); }
    {   Machine m; Svc("cbz_tbz", m, 2);
        // cbz x1 taken (skip 99); cbnz x2 taken (skip 98); tbz bit4 of 0x10 not taken (+1); tbnz taken (skip +100); tbz bit0 taken (skip +1000)
        CHECK(m.cpu.state().x[0] == 1, "cbz/cbnz/tbz/tbnz: %llu", (unsigned long long)m.cpu.state().x[0]); }
    {   Machine m; Svc("load_store", m, 3);
        auto& x = m.cpu.state().x;
        CHECK(x[2] == 0xdef09abc56781234ull, "ldr x: %llx", (unsigned long long)x[2]);
        CHECK(x[3] == 0x56781234ull, "ldr w zero-extends: %llx", (unsigned long long)x[3]);
        CHECK(x[4] == 0x5678, "ldrh at +2: %llx", (unsigned long long)x[4]);
        CHECK(x[5] == 0xde, "ldrb at +7: %llx", (unsigned long long)x[5]);
        CHECK(x[7] == ~0ull, "ldrsb to x: %llx", (unsigned long long)x[7]);
        CHECK(x[8] == 0xFFFFFFFFull, "ldrsb to w zero-extends the upper half: %llx", (unsigned long long)x[8]);
        CHECK(x[10] == 0xFF, "ldrb: %llx", (unsigned long long)x[10]);
        CHECK(x[11] == ~0ull, "ldrsh to x: %llx", (unsigned long long)x[11]);
        CHECK(x[12] == ~0ull, "ldrsw to x: %llx", (unsigned long long)x[12]);
        CHECK(x[13] == 0x00def09abc567812ull, "ldur at +1 (unaligned): %llx", (unsigned long long)x[13]);
        CHECK(x[14] == 0x34, "sturb/ldrb: %llx", (unsigned long long)x[14]); }
    {   Machine m; Svc("index_modes", m, 4);
        auto& x = m.cpu.state().x;
        CHECK(x[10] == 0x2008, "pre-index writes back before the access: %llx", (unsigned long long)x[10]);
        CHECK(x[11] == 0x2018, "post-index adds after the access: %llx", (unsigned long long)x[11]);
        CHECK(x[12] == 0x11 && x[13] == 0, "str pre-index stored at the new address, not the old (%llx %llx)", (unsigned long long)x[12], (unsigned long long)x[13]);
        CHECK(x[5] == 0x22 && x[3] == 0x22 && x[4] == 0, "post-index stored at the old address, overwriting the earlier value (x3=%llx x4=%llx x5=%llx)", (unsigned long long)x[3], (unsigned long long)x[4], (unsigned long long)x[5]); }
    {   Machine m; Svc("pairs", m, 5);
        auto& x = m.cpu.state().x;
        CHECK(m.Mem64(0x2000) == 1 && m.Mem64(0x2008) == 2 && m.Mem64(0x2010) == 3 && m.Mem64(0x2018) == 4, "stp layout");
        CHECK(x[10] == 0x2010, "stp pre-index writeback: %llx", (unsigned long long)x[10]);
        CHECK(x[5] == 1 && x[6] == 2, "ldp offset: %llu %llu", (unsigned long long)x[5], (unsigned long long)x[6]);
        CHECK(x[7] == 3 && x[8] == 4 && x[11] == 0x2030, "ldp post-index: %llu %llu base %llx", (unsigned long long)x[7], (unsigned long long)x[8], (unsigned long long)x[11]);
        CHECK(x[14] == (u64)-5 && x[15] == 6, "ldpsw sign-extends: %llx %llx", (unsigned long long)x[14], (unsigned long long)x[15]);
        CHECK(x[16] == 0xFFFFFFFBull && x[17] == 6, "ldp w: %llx %llx", (unsigned long long)x[16], (unsigned long long)x[17]); }
    {   Machine m; Svc("reg_offset", m, 6);
        auto& x = m.cpu.state().x;
        CHECK(x[2] == 0x77, "register offset with lsl #3: %llx", (unsigned long long)x[2]);
        CHECK(x[4] == m.Mem64(0x2000 - 8) && true, "sxtw register offset reaches below the base");
        CHECK(x[7] == 0xBEEF, "strh [x9, x5, lsl #1] then ldrh: %llx", (unsigned long long)x[7]);
        CHECK(x[8] == 0xBE, "ldrb [x9, x16] reads the high byte of the halfword: %llx", (unsigned long long)x[8]); }
    {   Machine m; Svc("literal", m, 8);
        auto& x = m.cpu.state().x;
        CHECK(x[0] == 0x1122334455667788ull && x[1] == 0x55667788ull, "ldr literal: %llx %llx", (unsigned long long)x[0], (unsigned long long)x[1]);
        CHECK(x[2] == (u64)(i64)(i32)0xfffffff0u, "ldrsw literal: %llx", (unsigned long long)x[2]);
        CHECK(x[3] == kBase + 0x18 && x[4] == (kBase & ~0xFFFull), "adr %llx adrp %llx", (unsigned long long)x[3], (unsigned long long)x[4]); }
    {   Machine m; Svc("exclusive", m, 9);
        auto& x = m.cpu.state().x;
        CHECK(x[3] == 0 && x[4] == 6, "stxr succeeds after ldxr (status %llu, value %llu)", (unsigned long long)x[3], (unsigned long long)x[4]);
        CHECK(x[5] == 1 && x[6] == 6, "a second stxr without ldxr fails and writes nothing (status %llu, value %llu)", (unsigned long long)x[5], (unsigned long long)x[6]);
        CHECK(x[8] == 1 && x[10] == 6, "clrex clears the monitor (status %llu, value %llu)", (unsigned long long)x[8], (unsigned long long)x[10]);
        CHECK(x[11] == 6 && x[12] == 5, "ldar/stlr behave as plain accesses (%llu %llu)", (unsigned long long)x[11], (unsigned long long)x[12]); }
    {   Machine m; Svc("crc", m, 11);
        auto& x = m.cpu.state().x;
        const u64 exp[8] = {0xbdbdf21c, 0xc0136dbe, 0x1ef2778b, 0xdc143efb, 0xf36e6f75, 0xe69501f6, 0x79e2e1de, 0x39fd25ba}; // zlib and a bitwise MSB-first CRC32C (check value e3069283 for "123456789")
        const int reg[8] = {2, 3, 4, 5, 6, 7, 8, 10};
        for (int k = 0; k < 8; ++k) CHECK(x[reg[k]] == exp[k], "crc32 step %d: %llx vs %llx", k, (unsigned long long)x[reg[k]], (unsigned long long)exp[k]); }
    {   Machine m; Svc("excl_pair", m, 12);
        auto& x = m.cpu.state().x;
        CHECK(x[3] == 15 && x[4] == 26 && x[5] == 0 && x[6] == 15 && x[7] == 26, "stxp succeeds after ldxp");
        CHECK(x[8] == 1, "stxp without a monitor fails (%llu)", (unsigned long long)x[8]);
        CHECK(x[10] == 15 && x[11] == 0, "ldxp of two 32-bit registers reads 8 bytes: %llx %llx", (unsigned long long)x[10], (unsigned long long)x[11]);
        CHECK(x[12] == 15 && x[13] == 26 && x[14] == 0 && x[15] == 5 && x[16] == 6, "ldaxp re-arms the 16-byte monitor and stlxp succeeds (status %llu)", (unsigned long long)x[14]); }
    {   Machine m; u64 inval = 0; m.cpu.on_icache_invalidate = [&](u64 a) { inval = a; };
        Svc("cache_ops", m, 13);
        auto& x = m.cpu.state().x;
        CHECK(x[2] == ~0ull && x[3] == 0 && x[4] == 0, "dc zva zeroes exactly the 64-byte block (%llx %llx %llx)", (unsigned long long)x[2], (unsigned long long)x[3], (unsigned long long)x[4]);
        CHECK(inval == 0x2000, "ic ivau reports the address (%llx)", (unsigned long long)inval);
        CHECK(x[5] == 0x8444C004 && x[6] == 4, "ctr_el0 / dczid_el0 defaults"); }
    {   Machine m; m.cpu.state().tpidrro_el0 = 0xCAFE; m.cpu.state().cntvct_el0 = 424242; Svc("sysregs", m, 10);
        auto& x = m.cpu.state().x;
        CHECK(m.cpu.state().tpidr_el0 == 0x1234 && x[2] == 0x1234 && x[3] == 0xCAFE, "tpidr_el0 / tpidrro_el0");
        CHECK(x[4] == 19200000 && x[5] == 424242, "cntfrq / cntvct (host-provided): %llu %llu", (unsigned long long)x[4], (unsigned long long)x[5]);
        CHECK(x[7] == 0xA0000000ull && x[8] == 0, "msr/mrs nzcv, and b.mi taken from the N flag: %llx %llu", (unsigned long long)x[7], (unsigned long long)x[8]); }
    {   Machine m; m.Load(Prog("fault_store").words);
        const auto h = m.cpu.Run(100);
        CHECK(h.reason == Halt::MemoryFault && h.access == Access::Write && h.fault == MemFault::Unmapped && h.addr == (0x7000ull << 16) + 8, "store fault: reason %d addr %llx", (int)h.reason, (unsigned long long)h.addr);
        CHECK(m.cpu.state().pc == kBase + 8, "pc stays at the faulting instruction (%llx)", (unsigned long long)m.cpu.state().pc); }
    {   Machine m; m.Load(Prog("fault_fetch").words);
        const auto h = m.cpu.Run(100);
        CHECK(h.reason == Halt::MemoryFault && h.access == Access::Execute && h.addr == (0x7000ull << 16), "fetch fault: reason %d addr %llx", (int)h.reason, (unsigned long long)h.addr); }
    { // an instruction only ever comes from its own group (bits 28:25): SVE words once decoded as SIMD, which an
      // ARM64 host running them as they are found out
        long wrong = 0;
        u32 first = 0;
        u64 x = 0x9E3779B97F4A7C15ull;
        for (int k = 0; k < 4000000; ++k) {
            x ^= x << 13; x ^= x >> 7; x ^= x << 17;
            const u32 w = static_cast<u32>(x >> 16), group = w >> 25 & 15;
            const Inst d = Decode(w);
            if (d.op == Op::Undefined || d.op == Op::Unsupported) continue;
            bool fp = false;
            switch (d.op) {
            case Op::Simd: case Op::FpData1: case Op::FpData2: case Op::FpData3: case Op::FpConv: case Op::FpCompare: case Op::FpImm: case Op::FpCondCmp: case Op::FpCondSel: fp = true; break;
            default: break;
            }
            const bool simd_group = (group & 7) == 7, other_group = (group & 5) == 4 || (group & 14) == 8 || (group & 14) == 10 || (group & 7) == 5;
            if (fp ? !simd_group : !other_group) { if (!wrong++) first = w; }
        }
        CHECK(wrong == 0, "%ld words decoded outside their group, the first %08x", wrong, first);
        CHECK(Decode(0x64226420).op == Op::Unsupported, "an SVE2 word");
    }
    {   Machine m; m.Load(Prog("simd_unsupported").words);
        const auto h = m.cpu.Run(100);
        CHECK(h.reason == Halt::Unsupported && std::string(h.what).find("three-register extension") != std::string::npos && m.cpu.state().x[0] == 1, "unsupported SIMD-space instruction is reported, not skipped: reason %d (%s) x0=%llu", (int)h.reason, h.what, (unsigned long long)m.cpu.state().x[0]); }
    {   Machine m; m.Load(Prog("brk").words);
        const auto h = m.cpu.Run(100);
        CHECK(h.reason == Halt::Brk && h.imm == 0x123, "brk: reason %d imm %x", (int)h.reason, h.imm); }
    {   Machine m; m.Load({0x00000000u}); // UDF #0
        const auto h = m.cpu.Run(10);
        CHECK(h.reason == Halt::Undefined, "udf is undefined"); }
    {   Machine m; m.Load({0xd503201fu, 0xd503201fu, 0xd503201fu});
        const auto h = m.cpu.Run(2);
        CHECK(h.reason == Halt::StepLimit && m.cpu.state().pc == kBase + 8, "step limit"); }
    {   Machine m; m.cpu.state().sp = 0x3000; // SP as base and as add/sub destination, XZR elsewhere
        m.Load({0xd10043ffu /* sub sp, sp, #16 */, 0x910043e0u /* add x0, sp, #16 */, 0xaa1f03e1u /* mov x1, xzr */, 0xd4000001u});
        m.cpu.Run(10);
        CHECK(m.cpu.state().sp == 0x2ff0 && m.cpu.state().x[0] == 0x3000 && m.cpu.state().x[1] == 0, "sp handling"); }
}

} // namespace

int main() {
    TestBitmaskImmediates();
    TestAlu();
    TestFp16Gate();
    TestCrypto();
    TestPrograms();
    std::printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
