// SPDX-License-Identifier: GPL-3.0-or-later
// NEXUS AArch64 Cryptography Extension. Original NEXUS code (see a64_crypto.h for sources).
#include "cpu/a64_crypto.h"

#include <array>
#include <cstring>

namespace nexus::cpu::crypto {

namespace {

// ---- GF(2^8) with the AES polynomial x^8 + x^4 + x^3 + x + 1 ----
constexpr u8 XTime(u8 a) { return static_cast<u8>((a << 1) ^ ((a & 0x80) ? 0x1B : 0)); }
constexpr u8 GMul(u8 a, u8 b) {
    u8 r = 0;
    while (b) {
        if (b & 1) r ^= a;
        a = XTime(a);
        b >>= 1;
    }
    return r;
}
constexpr u8 Rotl8(u8 x, int s) { return static_cast<u8>((x << s) | (x >> (8 - s))); }

// The S-box as FIPS-197 5.1.1 defines it: multiplicative inverse, then the affine transform.
struct Sboxes {
    std::array<u8, 256> fwd{}, inv{};
    constexpr Sboxes() {
        for (int x = 0; x < 256; ++x) {
            u8 invx = 0;
            if (x) {
                for (int y = 1; y < 256; ++y)
                    if (GMul(static_cast<u8>(x), static_cast<u8>(y)) == 1) { invx = static_cast<u8>(y); break; }
            }
            const u8 s = static_cast<u8>(invx ^ Rotl8(invx, 1) ^ Rotl8(invx, 2) ^ Rotl8(invx, 3) ^ Rotl8(invx, 4) ^ 0x63);
            fwd[x] = s;
            inv[s] = static_cast<u8>(x);
        }
    }
};
const Sboxes& Box() {
    static const Sboxes b;
    return b;
}

// State byte (row r, column c) is byte r + 4c, as in the Arm pseudocode's AES helpers.
void ShiftRows(u8 s[16], bool inverse) {
    u8 t[16];
    for (int c = 0; c < 4; ++c)
        for (int r = 0; r < 4; ++r) {
            const int src = inverse ? (c - r + 4) % 4 : (c + r) % 4;
            t[r + 4 * c] = s[r + 4 * src];
        }
    std::memcpy(s, t, 16);
}

void MixColumns(u8 s[16], bool inverse) {
    for (int c = 0; c < 4; ++c) {
        u8* col = s + 4 * c;
        const u8 a0 = col[0], a1 = col[1], a2 = col[2], a3 = col[3];
        if (!inverse) {
            col[0] = static_cast<u8>(GMul(a0, 2) ^ GMul(a1, 3) ^ a2 ^ a3);
            col[1] = static_cast<u8>(a0 ^ GMul(a1, 2) ^ GMul(a2, 3) ^ a3);
            col[2] = static_cast<u8>(a0 ^ a1 ^ GMul(a2, 2) ^ GMul(a3, 3));
            col[3] = static_cast<u8>(GMul(a0, 3) ^ a1 ^ a2 ^ GMul(a3, 2));
        } else {
            col[0] = static_cast<u8>(GMul(a0, 14) ^ GMul(a1, 11) ^ GMul(a2, 13) ^ GMul(a3, 9));
            col[1] = static_cast<u8>(GMul(a0, 9) ^ GMul(a1, 14) ^ GMul(a2, 11) ^ GMul(a3, 13));
            col[2] = static_cast<u8>(GMul(a0, 13) ^ GMul(a1, 9) ^ GMul(a2, 14) ^ GMul(a3, 11));
            col[3] = static_cast<u8>(GMul(a0, 11) ^ GMul(a1, 13) ^ GMul(a2, 9) ^ GMul(a3, 14));
        }
    }
}

// ---- 32-bit word helpers for SHA (element e of a register = bytes 4e..4e+3) ----
u32 El(const u8 v[16], int e) {
    u32 x;
    std::memcpy(&x, v + 4 * e, 4);
    return x;
}
void SetEl(u8 v[16], int e, u32 x) { std::memcpy(v + 4 * e, &x, 4); }
constexpr u32 Rol(u32 x, int s) { return (x << s) | (x >> (32 - s)); }
constexpr u32 Ror(u32 x, int s) { return (x >> s) | (x << (32 - s)); }
constexpr u32 Choose(u32 x, u32 y, u32 z) { return ((y ^ z) & x) ^ z; }
constexpr u32 Parity(u32 x, u32 y, u32 z) { return x ^ y ^ z; }
constexpr u32 Majority(u32 x, u32 y, u32 z) { return (x & y) | ((x | y) & z); }

} // namespace

void Aese(u8 d[16], const u8 n[16]) {
    for (int k = 0; k < 16; ++k) d[k] ^= n[k];
    ShiftRows(d, false);
    for (int k = 0; k < 16; ++k) d[k] = Box().fwd[d[k]];
}
void Aesd(u8 d[16], const u8 n[16]) {
    for (int k = 0; k < 16; ++k) d[k] ^= n[k];
    ShiftRows(d, true);
    for (int k = 0; k < 16; ++k) d[k] = Box().inv[d[k]];
}
void Aesmc(u8 d[16], const u8 n[16]) {
    std::memcpy(d, n, 16);
    MixColumns(d, false);
}
void Aesimc(u8 d[16], const u8 n[16]) {
    std::memcpy(d, n, 16);
    MixColumns(d, true);
}

void Sha1Hash(int op, u8 d[16], const u8 n[16], const u8 m[16]) {
    u32 x[4] = {El(d, 0), El(d, 1), El(d, 2), El(d, 3)};
    u32 y = El(n, 0);
    for (int e = 0; e < 4; ++e) {
        const u32 t = op == 0 ? Choose(x[1], x[2], x[3]) : op == 1 ? Parity(x[1], x[2], x[3]) : Majority(x[1], x[2], x[3]);
        y = y + Rol(x[0], 5) + t + El(m, e);
        x[1] = Rol(x[1], 30);
        // <Y, X> = ROL(Y : X, 32): the 160-bit value rotates one word left
        const u32 top = x[3];
        x[3] = x[2]; x[2] = x[1]; x[1] = x[0]; x[0] = y;
        y = top;
    }
    for (int e = 0; e < 4; ++e) SetEl(d, e, x[e]);
}

void Sha1H(u8 d[16], const u8 n[16]) {
    std::memset(d, 0, 16);
    SetEl(d, 0, Rol(El(n, 0), 30));
}

void Sha1Su0(u8 d[16], const u8 n[16], const u8 m[16]) {
    u8 r[16];
    std::memcpy(r, d + 8, 8);  // result<63:0> = op1<127:64>
    std::memcpy(r + 8, n, 8);  // result<127:64> = op2<63:0>
    for (int k = 0; k < 16; ++k) r[k] ^= d[k] ^ m[k];
    std::memcpy(d, r, 16);
}

void Sha1Su1(u8 d[16], const u8 n[16]) {
    u32 t[4];
    for (int e = 0; e < 4; ++e) t[e] = El(d, e) ^ (e < 3 ? El(n, e + 1) : 0); // X EOR LSR(Y, 32)
    const u32 w0 = Rol(t[0], 1), w1 = Rol(t[1], 1), w2 = Rol(t[2], 1), w3 = Rol(t[3], 1) ^ Rol(t[0], 2);
    SetEl(d, 0, w0); SetEl(d, 1, w1); SetEl(d, 2, w2); SetEl(d, 3, w3);
}

void Sha256H(u8 d[16], const u8 n[16], const u8 m[16], bool part1) {
    // SHA256H:  SHA256hash(X = Vd, Y = Vn, W, TRUE); SHA256H2: SHA256hash(X = Vn, Y = Vd, W, FALSE)
    u32 x[4], y[4];
    for (int e = 0; e < 4; ++e) {
        x[e] = part1 ? El(d, e) : El(n, e);
        y[e] = part1 ? El(n, e) : El(d, e);
    }
    for (int e = 0; e < 4; ++e) {
        const u32 chs = Choose(y[0], y[1], y[2]);
        const u32 maj = Majority(x[0], x[1], x[2]);
        const u32 t = y[3] + (Ror(y[0], 6) ^ Ror(y[0], 11) ^ Ror(y[0], 25)) + chs + El(m, e);
        x[3] = t + x[3];
        y[3] = t + (Ror(x[0], 2) ^ Ror(x[0], 13) ^ Ror(x[0], 22)) + maj;
        // <Y, X> = ROL(Y : X, 32): the 256-bit value rotates one word left
        const u32 xtop = x[3], ytop = y[3];
        x[3] = x[2]; x[2] = x[1]; x[1] = x[0]; x[0] = ytop;
        y[3] = y[2]; y[2] = y[1]; y[1] = y[0]; y[0] = xtop;
    }
    for (int e = 0; e < 4; ++e) SetEl(d, e, part1 ? x[e] : y[e]);
}

void Sha256Su0(u8 d[16], const u8 n[16]) {
    // T = operand2<31:0> : operand1<127:32>
    const u32 t[4] = {El(d, 1), El(d, 2), El(d, 3), El(n, 0)};
    u32 r[4];
    for (int e = 0; e < 4; ++e) r[e] = (Ror(t[e], 7) ^ Ror(t[e], 18) ^ (t[e] >> 3)) + El(d, e);
    for (int e = 0; e < 4; ++e) SetEl(d, e, r[e]);
}

void Sha256Su1(u8 d[16], const u8 n[16], const u8 m[16]) {
    // T0 = operand3<31:0> : operand2<127:32>
    const u32 t0[4] = {El(n, 1), El(n, 2), El(n, 3), El(m, 0)};
    auto s1 = [](u32 x) { return Ror(x, 17) ^ Ror(x, 19) ^ (x >> 10); };
    u32 r[4];
    for (int e = 0; e < 2; ++e) r[e] = s1(El(m, e + 2)) + El(d, e) + t0[e];
    for (int e = 2; e < 4; ++e) r[e] = s1(r[e - 2]) + El(d, e) + t0[e];
    for (int e = 0; e < 4; ++e) SetEl(d, e, r[e]);
}

void Pmull64(u8 d[16], u64 a, u64 b) {
    u64 lo = 0, hi = 0;
    for (int k = 0; k < 64; ++k)
        if ((b >> k) & 1) {
            lo ^= a << k;
            if (k) hi ^= a >> (64 - k);
        }
    std::memcpy(d, &lo, 8);
    std::memcpy(d + 8, &hi, 8);
}

} // namespace nexus::cpu::crypto
