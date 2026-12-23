// SPDX-License-Identifier: GPL-3.0-or-later
// SHA3-256 (FIPS 202), for the archives of newer SDKs. Original NEXUS code written from the standard.
#pragma once
#include <array>
#include <bit>
#include <span>

#include "common/types.h"

namespace nexus {

inline std::array<u8, 32> Sha3_256(std::span<const u8> data) {
    constexpr size_t kRate = 136;
    u64 a[25] = {}; // lane (x, y) at x + 5 y
    auto permute = [&] {
        u8 lfsr = 1;
        for (int round = 0; round < 24; ++round) {
            u64 c[5], b[25];
            for (int x = 0; x < 5; ++x) c[x] = a[x] ^ a[x + 5] ^ a[x + 10] ^ a[x + 15] ^ a[x + 20];
            for (int i = 0; i < 25; ++i) a[i] ^= c[(i + 4) % 5] ^ std::rotl(c[(i + 1) % 5], 1);
            b[0] = a[0];
            for (int t = 0, x = 1, y = 0; t < 24; ++t) { // rho and pi along their one cycle
                const int nx = y, ny = (2 * x + 3 * y) % 5;
                b[nx + 5 * ny] = std::rotl(a[x + 5 * y], (t + 1) * (t + 2) / 2 % 64);
                x = nx; y = ny;
            }
            for (int y = 0; y < 25; y += 5)
                for (int x = 0; x < 5; ++x) a[y + x] = b[y + x] ^ (~b[y + (x + 1) % 5] & b[y + (x + 2) % 5]);
            for (int j = 0; j <= 6; ++j) { // the round constant's bits
                if (lfsr & 1) a[0] ^= u64{1} << ((1 << j) - 1);
                lfsr = static_cast<u8>(lfsr << 1 ^ (lfsr & 0x80 ? 0x71 : 0));
            }
        }
    };
    size_t at = 0;
    auto put = [&](u8 v) { a[at / 8] ^= u64{v} << (at % 8 * 8); };
    for (u8 v : data) { put(v); if (++at == kRate) { permute(); at = 0; } }
    put(0x06);
    at = kRate - 1;
    put(0x80);
    permute();
    std::array<u8, 32> out;
    for (size_t i = 0; i < 32; ++i) out[i] = static_cast<u8>(a[i / 8] >> (i % 8 * 8));
    return out;
}

} // namespace nexus
