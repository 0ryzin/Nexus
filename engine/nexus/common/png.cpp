// SPDX-License-Identifier: GPL-3.0-or-later
// PNG writer (common/png.h). Original NEXUS code.
#include "common/png.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>

namespace nexus {
namespace {
struct Bits {
    std::vector<u8>& out;
    u64 acc = 0;
    u32 n = 0;
    void Put(u32 v, u32 count) { // least significant bit first
        acc |= u64{v} << n;
        for (n += count; n >= 8; n -= 8, acc >>= 8) out.push_back(static_cast<u8>(acc));
    }
    void Code(u32 v, u32 count) { // a Huffman code: its first bit first
        u32 r = 0;
        for (u32 i = 0; i < count; ++i) r |= (v >> i & 1) << (count - 1 - i);
        Put(r, count);
    }
    void Literal(u32 s) { // the fixed codes of RFC 1951, 3.2.6
        if (s < 144) Code(0x30 + s, 8);
        else if (s < 256) Code(0x190 + s - 144, 9);
        else if (s < 280) Code(s - 256, 7);
        else Code(0xC0 + s - 280, 8);
    }
    void Match(u32 length, u32 distance) {
        static constexpr u16 lbase[] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
        static constexpr u8 lextra[] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
        static constexpr u16 dbase[] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
        const u32 l = static_cast<u32>(std::upper_bound(std::begin(lbase), std::end(lbase), length) - std::begin(lbase)) - 1;
        Literal(257 + l);
        Put(length - lbase[l], lextra[l]);
        const u32 d = static_cast<u32>(std::upper_bound(std::begin(dbase), std::end(dbase), distance) - std::begin(dbase)) - 1;
        Code(d, 5);
        Put(distance - dbase[d], d < 4 ? 0 : d / 2 - 1);
    }
};
u32 Crc(std::span<const u8> d) {
    static const auto table = [] {
        std::array<u32, 256> t{};
        for (u32 i = 0; i < 256; ++i) { u32 c = i; for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1; t[i] = c; }
        return t;
    }();
    u32 c = ~0u;
    for (u8 b : d) c = table[(c ^ b) & 0xFF] ^ (c >> 8);
    return ~c;
}
void Be32(std::vector<u8>& o, u32 v) { for (int s = 24; s >= 0; s -= 8) o.push_back(static_cast<u8>(v >> s)); }
void Chunk(std::vector<u8>& o, const char* type, std::span<const u8> data) {
    Be32(o, static_cast<u32>(data.size()));
    const size_t at = o.size();
    o.insert(o.end(), type, type + 4);
    o.insert(o.end(), data.begin(), data.end());
    Be32(o, Crc(std::span<const u8>(o).subspan(at)));
}
} // namespace

std::vector<u8> Deflate(std::span<const u8> d) {
    std::vector<u8> out = {0x78, 0x01};
    Bits b{out};
    b.Put(1, 1); // the only block,
    b.Put(1, 2); // with the fixed codes
    std::vector<i32> head(1 << 15, -1), prev(d.size(), -1);
    const auto hash = [&](size_t i) { return ((d[i] << 16 | d[i + 1] << 8 | d[i + 2]) * 0x9E3779B1u) >> 17; };
    for (size_t i = 0; i < d.size();) {
        u32 best = 0, distance = 0;
        if (i + 3 <= d.size()) {
            const u32 room = static_cast<u32>(std::min<size_t>(258, d.size() - i));
            i32 at = head[hash(i)];
            for (int tries = 0; at >= 0 && i - static_cast<size_t>(at) <= 32768 && tries < 8; ++tries, at = prev[static_cast<size_t>(at)]) {
                u32 n = 0;
                while (n < room && d[static_cast<size_t>(at) + n] == d[i + n]) ++n;
                if (n > best) { best = n; distance = static_cast<u32>(i - static_cast<size_t>(at)); }
            }
        }
        const size_t n = best >= 3 ? best : 1;
        if (best >= 3) b.Match(best, distance); else b.Literal(d[i]);
        for (size_t k = 0; k < n; ++k, ++i) if (i + 3 <= d.size()) { i32& h = head[hash(i)]; prev[i] = h; h = static_cast<i32>(i); }
    }
    b.Literal(256);
    b.Put(0, 7); // to a whole byte
    u32 a = 1, s = 0; // Adler-32
    for (u8 v : d) { a = (a + v) % 65521; s = (s + a) % 65521; }
    Be32(out, s << 16 | a);
    return out;
}

std::vector<u8> EncodePng(std::span<const u8> rgba, u32 w, u32 h) {
    std::vector<u8> raw;
    raw.reserve((size_t{w} * 3 + 1) * h);
    std::vector<u8> row(size_t{w} * 3), above(size_t{w} * 3, 0);
    for (u32 y = 0; y < h; ++y) {
        const u8* p = rgba.data() + size_t{y} * w * 4;
        for (u32 x = 0; x < w; ++x) std::memcpy(&row[size_t{x} * 3], p + size_t{x} * 4, 3);
        raw.push_back(4); // Paeth filter
        for (size_t i = 0; i < row.size(); ++i) {
            const int a = i >= 3 ? row[i - 3] : 0, b = above[i], c = i >= 3 ? above[i - 3] : 0, q = a + b - c;
            const int pa = std::abs(q - a), pb = std::abs(q - b), pc = std::abs(q - c);
            raw.push_back(static_cast<u8>(row[i] - (pa <= pb && pa <= pc ? a : pb <= pc ? b : c)));
        }
        std::swap(row, above);
    }
    std::vector<u8> out = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'}, head;
    Be32(head, w);
    Be32(head, h);
    head.insert(head.end(), {8, 2, 0, 0, 0}); // 8 bits a channel, RGB
    Chunk(out, "IHDR", head);
    Chunk(out, "IDAT", Deflate(raw));
    Chunk(out, "IEND", {});
    return out;
}

} // namespace nexus
