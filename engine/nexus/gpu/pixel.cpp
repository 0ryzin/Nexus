// SPDX-License-Identifier: GPL-3.0-or-later
// Pixels of colour formats as floats. Original NEXUS code; see pixel.h.
#include "gpu/pixel.h"

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstring>

namespace nexus::gpu {

namespace {
using L = PixelLayout;

float ToLinear(float c) { return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f); }
float ToSrgb(float c) { return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f; }
float LinearOf8(u8 v) {
    static const std::array<float, 256> t = [] { std::array<float, 256> r{}; for (u32 i = 0; i < 256; ++i) r[i] = ToLinear(i / 255.0f); return r; }();
    return t[v];
}
u32 Unorm(float v, u32 top) { return v > 0.0f ? static_cast<u32>(std::min(v, 1.0f) * static_cast<float>(top) + 0.5f) : 0; } // (NaN: 0)
i32 Snorm(float v, i32 top) { return static_cast<i32>(std::lround((v == v ? std::clamp(v, -1.0f, 1.0f) : 0.0f) * static_cast<float>(top))); }

// Unsigned floats of 11 and 10 bits: 5 bits of exponent, `m` of mantissa.
float SmallToF32(u32 v, u32 m) { return HalfToF32(static_cast<u16>(v << (10 - m))); }
u32 F32ToSmall(float f, u32 m) { // rounded towards zero, as the formats' specification allows; negatives are 0
    if (!(f == f)) return (31u << m) | 1;
    if (f <= 0.0f) return 0;
    if (std::isinf(f)) return 31u << m;
    const u32 bits = std::bit_cast<u32>(f), e = bits >> 23;
    if (e >= 127 + 16) return (30u << m) | ((1u << m) - 1); // the largest finite value
    if (e >= 113) return (e - 112) << m | (bits & 0x7FFFFF) >> (23 - m);
    if (e + 24 < 113) return 0;
    return (0x800000 | (bits & 0x7FFFFF)) >> (23 - m + 113 - e);
}
} // namespace

float HalfToF32(u16 h) { // exact
    const u32 sign = u32(h >> 15) << 31, e = (h >> 10) & 0x1F, m = h & 0x3FF;
    u32 bits;
    if (e == 0) {
        if (!m) bits = sign;
        else { // subnormal: normalise
            u32 mm = m, ee = 113;
            while (!(mm & 0x400)) { mm <<= 1; --ee; }
            bits = sign | (ee << 23) | ((mm & 0x3FF) << 13);
        }
    } else if (e == 31) {
        bits = sign | 0x7F800000u | (m << 13);
    } else {
        bits = sign | ((e + 112) << 23) | (m << 13);
    }
    return std::bit_cast<float>(bits);
}
u16 F32ToHalf(float f) {
    const u32 b = std::bit_cast<u32>(f), sign = (b >> 16) & 0x8000;
    const i32 e = i32((b >> 23) & 0xFF) - 127 + 15;
    u32 m = b & 0x7FFFFF;
    if (((b >> 23) & 0xFF) == 0xFF) return u16(sign | 0x7C00 | (m ? 0x200 : 0));
    if (e >= 31) return u16(sign | 0x7C00);
    if (e <= 0) {
        if (e < -10) return u16(sign);
        m |= 0x800000;
        const u32 shift = u32(14 - e), half = 1u << (shift - 1), rest = m & ((1u << shift) - 1);
        u32 r = m >> shift;
        if (rest > half || (rest == half && (r & 1))) ++r;
        return u16(sign | r);
    }
    u32 r = (u32(e) << 10) | (m >> 13);
    const u32 rest = m & 0x1FFF;
    if (rest > 0x1000 || (rest == 0x1000 && (r & 1))) ++r;
    return u16(sign | r);
}
PixelLayout PixelLayoutOf(u32 f) {
    switch (f) {
    case 0xC0: return {L::F32, 4};
    case 0xC3: return {L::F32, 4, false, false, true};
    case 0xC6: return {L::Unorm16, 4};
    case 0xC7: return {L::Snorm16, 4};
    case 0xCA: return {L::F16, 4};
    case 0xCB: return {L::F32, 2};
    case 0xCE: return {L::F16, 4, false, false, true};
    case 0xCF: return {L::Unorm8, 4, true};
    case 0xD0: return {L::Unorm8, 4, true, true};
    case 0xD1: return {L::Packed2101010, 4};
    case 0xD5: return {L::Unorm8, 4};
    case 0xD6: return {L::Unorm8, 4, false, true};
    case 0xD7: return {L::Snorm8, 4};
    case 0xDA: return {L::Unorm16, 2};
    case 0xDB: return {L::Snorm16, 2};
    case 0xDE: return {L::F16, 2};
    case 0xDF: return {L::Packed2101010, 4, true};
    case 0xE0: return {L::Packed111110, 3};
    case 0xE5: return {L::F32, 1};
    case 0xE6: return {L::Unorm8, 4, true, false, true};
    case 0xE7: return {L::Unorm8, 4, true, true, true};
    case 0xE8: return {L::Packed565, 3, true}; // blue in the low bits
    case 0xE9: return {L::Packed1555, 4, true};
    case 0xEA: return {L::Unorm8, 2};
    case 0xEB: return {L::Snorm8, 2};
    case 0xEE: return {L::Unorm16, 1};
    case 0xEF: return {L::Snorm16, 1};
    case 0xF2: return {L::F16, 1};
    case 0xF3: return {L::Unorm8, 1};
    case 0xF4: return {L::Snorm8, 1};
    case 0xF8: case 0xFB: case 0xFC: return {L::Packed1555, 4, true, false, true};
    case 0xF9: return {L::Unorm8, 4, false, false, true};
    case 0xFA: return {L::Unorm8, 4, false, true, true};
    default: return {};
    }
}

void DecodePixel(const PixelLayout& l, const u8* in, float out[4]) {
    out[0] = out[1] = out[2] = 0.0f;
    out[3] = 1.0f;
    u16 h = 0;
    u32 w = 0;
    switch (l.kind) {
    case L::Unorm8: for (u32 i = 0; i < l.comps; ++i) out[i] = l.srgb && i < 3 ? LinearOf8(in[i]) : in[i] / 255.0f; break;
    case L::Snorm8: for (u32 i = 0; i < l.comps; ++i) out[i] = std::max(static_cast<i8>(in[i]) / 127.0f, -1.0f); break;
    case L::Unorm16: for (u32 i = 0; i < l.comps; ++i) { std::memcpy(&h, in + 2 * i, 2); out[i] = h / 65535.0f; } break;
    case L::Snorm16: for (u32 i = 0; i < l.comps; ++i) { std::memcpy(&h, in + 2 * i, 2); out[i] = std::max(static_cast<i16>(h) / 32767.0f, -1.0f); } break;
    case L::F16: for (u32 i = 0; i < l.comps; ++i) { std::memcpy(&h, in + 2 * i, 2); out[i] = HalfToF32(h); } break;
    case L::F32: std::memcpy(out, in, 4u * l.comps); break;
    case L::Packed565: std::memcpy(&h, in, 2); out[0] = (h & 31) / 31.0f; out[1] = (h >> 5 & 63) / 63.0f; out[2] = (h >> 11) / 31.0f; break;
    case L::Packed1555:
        std::memcpy(&h, in, 2);
        for (u32 i = 0; i < 3; ++i) out[i] = (h >> (5 * i) & 31) / 31.0f;
        out[3] = static_cast<float>(h >> 15);
        break;
    case L::Packed2101010:
        std::memcpy(&w, in, 4);
        for (u32 i = 0; i < 3; ++i) out[i] = (w >> (10 * i) & 1023) / 1023.0f;
        out[3] = (w >> 30) / 3.0f;
        break;
    case L::Packed111110: std::memcpy(&w, in, 4); out[0] = SmallToF32(w & 0x7FF, 6); out[1] = SmallToF32(w >> 11 & 0x7FF, 6); out[2] = SmallToF32(w >> 22, 5); break;
    case L::None: break;
    }
    if (l.bgra) std::swap(out[0], out[2]);
    if (l.no_alpha) out[3] = 1.0f;
}

void EncodePixel(const PixelLayout& l, const float value[4], u8* out) {
    float v[4] = {value[0], value[1], value[2], l.no_alpha ? 1.0f : value[3]};
    if (l.bgra) std::swap(v[0], v[2]);
    if (l.srgb) for (u32 i = 0; i < 3; ++i) v[i] = v[i] > 0.0f ? ToSrgb(std::min(v[i], 1.0f)) : 0.0f;
    u16 h = 0;
    u32 w = 0;
    switch (l.kind) {
    case L::Unorm8: for (u32 i = 0; i < l.comps; ++i) out[i] = static_cast<u8>(Unorm(v[i], 255)); break;
    case L::Snorm8: for (u32 i = 0; i < l.comps; ++i) out[i] = static_cast<u8>(Snorm(v[i], 127)); break;
    case L::Unorm16: for (u32 i = 0; i < l.comps; ++i) { h = static_cast<u16>(Unorm(v[i], 65535)); std::memcpy(out + 2 * i, &h, 2); } break;
    case L::Snorm16: for (u32 i = 0; i < l.comps; ++i) { h = static_cast<u16>(Snorm(v[i], 32767)); std::memcpy(out + 2 * i, &h, 2); } break;
    case L::F16: for (u32 i = 0; i < l.comps; ++i) { h = F32ToHalf(v[i]); std::memcpy(out + 2 * i, &h, 2); } break;
    case L::F32: std::memcpy(out, v, 4u * l.comps); break;
    case L::Packed565: h = static_cast<u16>(Unorm(v[0], 31) | Unorm(v[1], 63) << 5 | Unorm(v[2], 31) << 11); std::memcpy(out, &h, 2); break;
    case L::Packed1555: h = static_cast<u16>(Unorm(v[0], 31) | Unorm(v[1], 31) << 5 | Unorm(v[2], 31) << 10 | Unorm(v[3], 1) << 15); std::memcpy(out, &h, 2); break;
    case L::Packed2101010: w = Unorm(v[0], 1023) | Unorm(v[1], 1023) << 10 | Unorm(v[2], 1023) << 20 | Unorm(v[3], 3) << 30; std::memcpy(out, &w, 4); break;
    case L::Packed111110: w = F32ToSmall(v[0], 6) | F32ToSmall(v[1], 6) << 11 | F32ToSmall(v[2], 5) << 22; std::memcpy(out, &w, 4); break;
    case L::None: break;
    }
}

} // namespace nexus::gpu
