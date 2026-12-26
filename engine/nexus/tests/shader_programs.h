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
constexpr u32 kOutputSystemC = 576; // the header bit of clip distance 0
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
    if (with_tex) a.Emit(0xdf40000000070000ull); // TXA: not translated yet
    a.Exit();
    return Bytes(h, a);
}

// Vertex programs A and B, run as one: A writes the position and leaves 0.5 in r9 (by two ways out, one of them taken
// when r8 is 0, which it is), B writes output 0 = attribute 1 with r9 as its second component.
inline std::vector<unsigned char> VertexA() {
    Header h;
    h.Set(0, 5, 1); h.Set(5, 5, 3); h.Set(10, 4, 1);
    h.Set(192, 4, 0xF); h.Set(428, 4, 0xF);
    shader_asm::Asm a;
    a.Emit(Ald(0, 0x80, 4));
    a.Emit(Ast(0, 0x70, 4));
    a.Mov32i(9, 0x3F000000);
    a.Mov32i(8, 0);
    a.Emit(Top(0x5b65) | (u64{7} << 0) | (u64{0} << 3) | (u64{8} << 8) | (u64{255} << 20) | (u64{7} << 39) | kPT); // ISETP.EQ p0 = r8 == 0
    a.Exit(0);
    a.Mov32i(9, 0);
    a.Exit();
    return Bytes(h, a);
}
inline std::vector<unsigned char> VertexB() {
    Header h;
    h.Set(0, 5, 1); h.Set(5, 5, 3); h.Set(10, 4, 1);
    h.Set(196, 4, 0xF); h.Set(432, 4, 0xF);
    shader_asm::Asm a;
    a.Emit(Ald(4, 0x90, 4));
    a.Emit(Ast(4, 0x80, 4));
    a.Emit(Ast(9, 0x84, 1));
    a.Exit();
    return Bytes(h, a);
}
// Vertex program: position = attribute 0, output 0 = the vertex id as it is (an integer), three times.
inline std::vector<unsigned char> VertexId() {
    Header h;
    h.Set(0, 5, 1); h.Set(5, 5, 3); h.Set(10, 4, 1);
    h.Set(192, 4, 0xF); h.Set(432, 4, 0xF); h.Set(428, 4, 0xF);
    shader_asm::Asm a;
    h.Set(336 + 15, 1, 1);
    a.Emit(Ald(0, 0x80, 4));
    a.Emit(Ald(4, 0x2FC, 1));
    for (u32 c = 1; c < 4; ++c) a.Mov32i(4 + c, 0);
    a.Emit(Ast(0, 0x70, 4));
    a.Emit(Ast(4, 0x80, 4));
    a.Exit();
    return Bytes(h, a);
}
// Vertex program: as Vertex, and clip distance 1 = attribute 1's w.
inline std::vector<unsigned char> VertexClip() {
    Header h;
    h.Set(0, 5, 1); h.Set(5, 5, 3); h.Set(10, 4, 1);
    h.Set(192, 4, 0xF); h.Set(196, 4, 0xF); h.Set(432, 4, 0xF); h.Set(428, 4, 0xF);
    h.Set(kOutputSystemC + 1, 1, 1);
    shader_asm::Asm a;
    a.Emit(Ald(0, 0x80, 4));
    a.Emit(Ald(4, 0x90, 4));
    a.Emit(Ast(0, 0x70, 4));
    a.Emit(Ast(4, 0x80, 4));
    a.Emit(Ast(7, 0x2C4, 1));
    a.Exit();
    return Bytes(h, a);
}
// OpenGL's fixed attributes. Vertex program: position = attribute 0, the front colour (0x280) = attribute 1, texture
// coordinate 3 (0x330) = attribute 1 the other way round, fog = its x.
inline std::vector<unsigned char> VertexFixed() {
    Header h;
    h.Set(0, 5, 1); h.Set(5, 5, 3); h.Set(10, 4, 1);
    h.Set(192, 4, 0xF); h.Set(196, 4, 0xF); h.Set(428, 4, 0xF); h.Set(560, 4, 0xF); h.Set(576 + 10, 1, 1); h.Set(592 + 12, 4, 0xF);
    shader_asm::Asm a;
    a.Emit(Ald(0, 0x80, 4));
    a.Emit(Ald(4, 0x90, 4));
    a.Emit(Ast(0, 0x70, 4));
    a.Emit(Ast(4, 0x280, 4));
    for (u32 c = 0; c < 4; ++c) a.Emit(Ast(4 + c, 0x330 + 4 * (3 - c), 1));
    a.Emit(Ast(4, 0x2E8, 1));
    a.Exit();
    return Bytes(h, a);
}
// Pixel program: the colour's x and y (as the state says: IPA.SC), texture coordinate 3's y (attribute 1's z), and the fog.
inline std::vector<unsigned char> PixelFixed() {
    Header h;
    h.Set(0, 5, 2); h.Set(5, 5, 3); h.Set(10, 4, 5);
    h.Set(448, 4, 2 | 2 << 2); h.Set(464 + 10, 1, 1); h.Set(480 + 2 * 13, 2, 2);
    h.Set(576, 4, 0xF);
    shader_asm::Asm a;
    a.Emit(Ipa(0, 0x280, 3));
    a.Emit(Ipa(1, 0x284, 3));
    a.Emit(Ipa(2, 0x334, 0));
    a.Emit(Ipa(3, 0x2E8, 0));
    a.Exit();
    return Bytes(h, a);
}
// Pixel program: colour 0 = input 0, not interpolated: the provoking vertex's values as they are.
inline std::vector<unsigned char> PixelFlat() {
    Header h;
    h.Set(0, 5, 2); h.Set(5, 5, 3); h.Set(10, 4, 5);
    for (u32 c = 0; c < 4; ++c) h.Set(192 + 2 * c, 2, 1);
    h.Set(576, 4, 0xF);
    shader_asm::Asm a;
    for (u32 c = 0; c < 4; ++c) a.Emit(Ipa(c, 0x80 + 4 * c, 2));
    a.Exit();
    return Bytes(h, a);
}
// Pixel program: colour 0 = (0.5, 0.5, 0.5, 1), colour 1 = (1, 0.5, 0, 1).
inline std::vector<unsigned char> PixelTwoColours() {
    Header h;
    h.Set(0, 5, 2); h.Set(5, 5, 3); h.Set(10, 4, 5);
    h.Set(576, 8, 0xFF);
    shader_asm::Asm a;
    const u32 half = 0x3F000000, one = 0x3F800000, v[8] = {half, half, half, one, one, half, 0, one};
    for (u32 c = 0; c < 8; ++c) a.Mov32i(c, v[c]);
    a.Exit();
    return Bytes(h, a);
}
// Pixel program: colour 0 = (front-face flag, 0, 0, 0) (reads a[0x3FC]).
inline std::vector<unsigned char> PixelFrontFace() {
    Header h;
    h.Set(0, 5, 2); h.Set(5, 5, 3); h.Set(10, 4, 5);
    h.Set(576, 4, 0xF);
    shader_asm::Asm a;
    a.Emit(Ipa(0, 0x3FC, 2));
    for (u32 c = 1; c < 4; ++c) a.Mov32i(c, 0);
    a.Exit();
    return Bytes(h, a);
}

// Geometry program: each of the three input vertices' position re-emitted, then a cut.
inline std::vector<unsigned char> Geometry() {
    Header h;
    h.Set(0, 5, 1); h.Set(5, 5, 3); h.Set(10, 4, 4);
    h.Set(120, 4, 7); h.Set(128, 12, 3); // triangle strip, three vertices
    h.Set(208, 4, 0xF); h.Set(428, 4, 0xF);
    shader_asm::Asm a;
    a.Mov32i(0, 0);
    for (u32 k = 0; k < 3; ++k) {
        a.Mov32i(1, k);
        a.Emit(Top(0xefd0) | 1 | (u64{1} << 8) | kPT);                                               // ISBERD r1 = r1
        a.Emit(Top(0xefd8) | 4 | (u64{0xFF} << 8) | (u64{0x70} << 20) | (u64{3} << 47) | (u64{1} << 39) | kPT); // ALD position of vertex r1
        a.Emit(Top(0xeff0) | 4 | (u64{0xFF} << 8) | (u64{0x70} << 20) | (u64{3} << 47) | (u64{0} << 39) | kPT); // AST position
        a.Emit(Top(0xf6e0) | 0 | (u64{0} << 8) | (u64{1} << 39) | kPT);                              // OUT.EMIT
    }
    a.Emit(Top(0xf6e0) | 0 | (u64{0} << 8) | (u64{2} << 39) | kPT);                                  // OUT.CUT
    a.Exit();
    return Bytes(h, a);
}
inline u64 AldV(u32 rd, u32 addr, u32 words, u32 vreg, bool out = false) { return Top(0xefd8) | rd | (u64{0xFF} << 8) | (u64{addr} << 20) | (u64{words - 1} << 47) | (u64{vreg} << 39) | (u64{out} << 32) | kPT; }
// Tessellation control program for patches of three vertices: each thread copies its own vertex's position and output 0.
// The stores name no vertex (RZ), which means the thread's own. Levels: 2, 3 and 5 at the sides, 4 inside.
inline std::vector<unsigned char> TessControl() {
    Header h;
    h.Set(0, 5, 1); h.Set(5, 5, 3); h.Set(10, 4, 2);
    h.Set(88, 8, 3);
    h.Set(192 - 4, 4, 0xF); h.Set(192, 4, 0xF); h.Set(428, 4, 0xF); h.Set(432, 4, 0xF);
    shader_asm::Asm a;
    a.Emit(Top(0xf0c8) | 0 | (u64{0x11} << 20) | kPT); // S2R r0 = the thread's number
    a.Emit(Top(0xefd0) | 0 | (u64{0} << 8) | kPT);     // ISBERD r0 = r0
    a.Emit(AldV(4, 0x70, 4, 0));
    a.Emit(AldV(8, 0x80, 4, 0));
    a.Emit(Ast(4, 0x70, 4));
    a.Emit(Ast(8, 0x80, 4));
    const u32 levels[4] = {0x40000000, 0x40400000, 0x40A00000, 0x40800000}; // 2, 3, 5, 4
    for (u32 k = 0; k < 4; ++k) a.Mov32i(12 + k, levels[k]);
    a.Emit(Ast(12, 0x000, 3) | (u64{1} << 31));
    a.Emit(Ast(15, 0x010, 1) | (u64{1} << 31));
    a.Exit();
    return Bytes(h, a);
}
// Tessellation evaluation program: position and output 0 weighted by the place in the triangle, so the picture is that
// of the triangle drawn as it is.
inline std::vector<unsigned char> TessEvaluation() {
    Header h;
    h.Set(0, 5, 1); h.Set(5, 5, 3); h.Set(10, 4, 3);
    h.Set(192 - 4, 4, 0xF); h.Set(192, 4, 0xF); h.Set(428, 4, 0xF); h.Set(432, 4, 0xF);
    shader_asm::Asm a;
    auto ffma = [&](u32 rd, u32 ra, u32 rb, u32 rc) { a.Emit(Top(0x59a0) | rd | (u64{ra} << 8) | (u64{rb} << 20) | (u64{rc} << 39) | kPT); };
    a.Emit(Top(0xf0c8) | 0 | kPT);                     // S2R r0 = the lane
    a.Emit(AldV(20, 0x2F0, 2, 0, true));               // u, v in r20, r21
    a.Mov32i(1, 0x3F800000);
    a.Mov32i(2, 0xBF800000);
    ffma(22, 20, 2, 1);                                // r22 = 1 - u - v
    ffma(22, 21, 2, 22);
    for (u32 c = 0; c < 8; ++c) a.Mov32i(8 + c, 0);
    for (u32 k = 0; k < 3; ++k) {
        a.Mov32i(3, k);
        a.Emit(Top(0xefd0) | 3 | (u64{3} << 8) | kPT); // ISBERD r3 = r3
        a.Emit(AldV(4, 0x70, 4, 3));
        for (u32 c = 0; c < 4; ++c) ffma(8 + c, 4 + c, 20 + k, 8 + c);
        a.Emit(AldV(4, 0x80, 4, 3));
        for (u32 c = 0; c < 4; ++c) ffma(12 + c, 4 + c, 20 + k, 12 + c);
    }
    a.Emit(Ast(8, 0x70, 4));
    a.Emit(Ast(12, 0x80, 4));
    a.Exit();
    return Bytes(h, a);
}
// Pixel program sampling texture handle 3 (2D) at input 0's x, y: colour 0 = the texel.
// `indexed`: red gets c[3][c[2][0x40]] added, a constant found by a number.
// `more`: this many further textures (handles 0x20 on), added to it.
inline std::vector<unsigned char> PixelWithTexture(bool indexed = false, u32 more = 0) {
    Header h;
    h.Set(0, 5, 2); h.Set(5, 5, 3); h.Set(10, 4, 5);
    for (u32 c = 0; c < 2; ++c) h.Set(192 + 2 * c, 2, 2);
    h.Set(576, 4, 0xF);
    shader_asm::Asm a;
    for (u32 c = 0; c < 2; ++c) a.Emit(Ipa(c, 0x80 + 4 * c, 0));
    // TEXS 2D (implicit level), rgba: r0, r1 and r2, r3; x in r0, y in r1; handle 3
    a.Emit((0xd8ull << 56) | (1ull << 53) | (4ull << 50) | (3ull << 36) | (2ull << 28) | (1ull << 20) | (0ull << 8) | 0 | (7ull << 16));
    for (u32 k = 0; k < more; ++k) { // (the coordinates again: the texel took their registers)
        for (u32 c = 0; c < 2; ++c) a.Emit(Ipa(8 + c, 0x80 + 4 * c, 0));
        a.Emit((0xd8ull << 56) | (1ull << 53) | (4ull << 50) | (u64{0x20 + k} << 36) | (10ull << 28) | (9ull << 20) | (8ull << 8) | 8 | (7ull << 16));
        for (u32 c = 0; c < 4; ++c) a.Emit(Top(0x5c58) | c | (u64{c} << 8) | (u64{8 + c} << 20) | kPT);
    }
    if (indexed) {
        a.Emit(Ldc(5, 2, 0x40));
        a.Emit((Ldc(6, 3, 0) & ~(u64{0xFF} << 8)) | (u64{5} << 8));
        a.Emit(Top(0x5c58) | 0 | (u64{0} << 8) | (u64{6} << 20) | kPT); // FADD r0 = r0 + r6
    }
    a.Exit();
    return Bytes(h, a);
}

} // namespace shader_programs
