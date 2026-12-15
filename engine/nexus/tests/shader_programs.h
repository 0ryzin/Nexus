// SPDX-License-Identifier: GPL-3.0-or-later
// Small vertex and pixel programs with shader program headers, for NEXUS's cache and draw tests.
// Encodings as in test_shader_graphics.cpp (checked with envydis).
#pragma once

#include <cstring>
#include <vector>

#include "shader_asm.h"

namespace shader_programs {

using shader_asm::u32;
using shader_asm::u64;

struct Header {
    u32 w[20] = {};
    void Set(u32 bit, u32 width, u32 v) { for (u32 k = 0; k < width; ++k) { const u32 b = bit + k; w[b / 32] = (w[b / 32] & ~(1u << (b % 32))) | (((v >> k) & 1) << (b % 32)); } }
};
inline u64 Top(u32 t) { return u64{t} << 48; }
constexpr u64 kPT = u64{7} << 16;
inline u64 Ald(u32 rd, u32 addr, u32 words) { return Top(0xefd8) | rd | (u64{0xFF} << 8) | (u64{addr} << 20) | (u64{words - 1} << 47) | (u64{0xFF} << 39) | kPT; }
inline u64 Ast(u32 rs, u32 addr, u32 words) { return Top(0xeff0) | rs | (u64{0xFF} << 8) | (u64{addr} << 20) | (u64{words - 1} << 47) | (u64{0xFF} << 39) | kPT; }
inline u64 Ipa(u32 rd, u32 addr, u32 mode) { return Top(0xe000) | rd | (u64{0xFF} << 8) | (u64{addr} << 28) | (u64{0xFF} << 20) | (u64{0xFF} << 39) | (u64{mode} << 54) | (u64{7} << 47) | kPT; }
inline u64 Ldc(u32 rd, u32 cb, u32 off) { return Top(0xef90) | rd | (u64{0xFF} << 8) | (u64{off} << 20) | (u64{cb} << 36) | (u64{4} << 48) | kPT; }

inline std::vector<unsigned char> Bytes(const Header& h, shader_asm::Asm& a) {
    const std::vector<u64> code = a.Finish();
    std::vector<unsigned char> out(80 + code.size() * 8);
    std::memcpy(out.data(), h.w, 80);
    std::memcpy(out.data() + 80, code.data(), code.size() * 8);
    return out;
}
// Vertex program: position = attribute 0, output 0 = attribute 1 (inputs and outputs declared).
inline std::vector<unsigned char> Vertex(u32 tweak = 0) {
    Header h;
    h.Set(0, 5, 1); h.Set(5, 5, 3); h.Set(10, 4, 1);
    h.Set(192, 4, 0xF); h.Set(196, 4, 0xF); h.Set(432, 4, 0xF); h.Set(428, 4, 0xF);
    shader_asm::Asm a;
    a.Emit(Ald(0, 0x80, 4));
    a.Emit(Ald(4, 0x90, 4));
    if (tweak) a.Mov32i(4, tweak);
    a.Emit(Ast(0, 0x70, 4));
    a.Emit(Ast(4, 0x80, 4));
    a.Exit();
    return Bytes(h, a);
}
// Pixel program: colour 0 = input 0 (perspective) with alpha from constant buffer 3, word 2.
inline std::vector<unsigned char> Pixel(bool with_tex = false) {
    Header h;
    h.Set(0, 5, 2); h.Set(5, 5, 3); h.Set(10, 4, 5);
    for (u32 c = 0; c < 4; ++c) h.Set(192 + 2 * c, 2, 2);
    h.Set(576, 4, 0xF);
    shader_asm::Asm a;
    for (u32 c = 0; c < 3; ++c) a.Emit(Ipa(c, 0x80 + 4 * c, 0));
    a.Emit(Ldc(3, 3, 8));
    if (with_tex) a.Emit(0xdeb8000000070000ull); // TEX.B: not translated yet
    a.Exit();
    return Bytes(h, a);
}

} // namespace shader_programs
