// SPDX-FileCopyrightText: 2026 NEXUS Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
// A fast hash of bytes, for this run's memory only (never on disk, not against an adversary). Original NEXUS code.
#pragma once
#include <array>
#include <cstring>

#include "common/types.h"

namespace nexus {

struct QuickHash {
    u64 h = 0x9E3779B97F4A7C15ull;
    static u64 Mix(u64 a, u64 b) { a = (a ^ b) * 0xD6E8FEB86659FD93ull; return a ^ a >> 32; }
    void U32(u32 v) { h = Mix(h, v); }
    void Bytes(const u8* p, size_t n) { // 32 bytes at a time
        u64 lane[4];
        Lanes(p, n, lane);
        for (u64 l : lane) h = Mix(h, l);
        for (size_t k = n & ~size_t{31}; k < n; ++k) h = Mix(h, p[k]);
    }
    // 128 bits, to stand for the bytes themselves.
    static std::array<u64, 2> Of(const u8* p, size_t n) {
        QuickHash a, b;
        u64 lane[4];
        a.Lanes(p, n, lane);
        b.h = Mix(a.h, n);
        for (int k = 0; k < 4; ++k) { a.h = Mix(a.h, lane[k]); b.h = Mix(b.h + lane[3 - k], lane[k] >> 7 | lane[k] << 57); }
        for (size_t k = n & ~size_t{31}; k < n; ++k) { a.h = Mix(a.h, p[k]); b.h = Mix(b.h, p[k] + 0x100u); }
        return {a.h, b.h};
    }

private:
    void Lanes(const u8* p, size_t n, u64 (&lane)[4]) const {
        const u64 start[4] = {h, h ^ 0xA0761D6478BD642Full, h ^ 0xE7037ED1A0B428DBull, h ^ 0x8EBC6AF09C88C6E3ull};
        std::memcpy(lane, start, 32);
        u64 w[4];
        for (; n >= 32; p += 32, n -= 32) {
            std::memcpy(w, p, 32);
            for (int k = 0; k < 4; ++k) lane[k] = Mix(lane[k], w[k]);
        }
    }
};

} // namespace nexus
