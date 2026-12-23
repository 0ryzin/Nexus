// SPDX-License-Identifier: GPL-3.0-or-later
// Maxwell 3D colour-target and vertex-attribute formats (values from NVIDIA's open-gpu-doc class
// header clb197.h, MIT): size and numeric kind, which the shader interface needs (integer render
// targets and vertex inputs are read and written as integers). The Vulkan formats are in
// gpu/vk/formats.cpp. Original NEXUS code.
#pragma once

#include "common/types.h"

namespace nexus::gpu {

enum class NumKind : u8 { Float, Sint, Uint }; // normalised and scaled values are floats to a shader

struct ColorFormatInfo {
    u32 nv = 0;            // SET_COLOR_TARGET_FORMAT value
    const char* name = nullptr;
    u32 bytes = 0;         // per pixel
    NumKind kind = NumKind::Float;
};

// Formats with unused bits where alpha would be: blending reads alpha as 1, and draws leave the bits as they are
// (what the GPU writes there is not confirmed).
inline bool UnusedAlpha(u32 nv) {
    switch (nv) {
    case 0xC3: case 0xC4: case 0xC5: case 0xCE: case 0xE6: case 0xE7: case 0xF8: case 0xF9: case 0xFA: case 0xFB: case 0xFC: case 0xFD: case 0xFE: return true;
    default: return false;
    }
}
// Alpha only: NEXUS keeps it as red (a texture header of such memory says the same: one component, read as alpha).
inline bool AlphaOnly(u32 nv) { return nv == 0xF7; }
// The colour-target formats NEXUS knows (null name for the others).
inline ColorFormatInfo ColorFormat(u32 nv) {
    struct E { u32 nv; const char* n; u32 b; NumKind k; };
    static const E t[] = {
        {0xC0, "RF32_GF32_BF32_AF32", 16, NumKind::Float}, {0xC1, "RS32_GS32_BS32_AS32", 16, NumKind::Sint},
        {0xC2, "RU32_GU32_BU32_AU32", 16, NumKind::Uint}, {0xC3, "RF32_GF32_BF32_X32", 16, NumKind::Float},
        {0xC4, "RS32_GS32_BS32_X32", 16, NumKind::Sint}, {0xC5, "RU32_GU32_BU32_X32", 16, NumKind::Uint},
        {0xC6, "R16_G16_B16_A16", 8, NumKind::Float}, {0xC7, "RN16_GN16_BN16_AN16", 8, NumKind::Float},
        {0xC8, "RS16_GS16_BS16_AS16", 8, NumKind::Sint}, {0xC9, "RU16_GU16_BU16_AU16", 8, NumKind::Uint},
        {0xCA, "RF16_GF16_BF16_AF16", 8, NumKind::Float}, {0xCB, "RF32_GF32", 8, NumKind::Float},
        {0xCC, "RS32_GS32", 8, NumKind::Sint}, {0xCD, "RU32_GU32", 8, NumKind::Uint},
        {0xCE, "RF16_GF16_BF16_X16", 8, NumKind::Float}, {0xCF, "A8R8G8B8", 4, NumKind::Float},
        {0xD0, "A8RL8GL8BL8", 4, NumKind::Float}, {0xD1, "A2B10G10R10", 4, NumKind::Float},
        {0xD2, "AU2BU10GU10RU10", 4, NumKind::Uint}, {0xD5, "A8B8G8R8", 4, NumKind::Float},
        {0xD6, "A8BL8GL8RL8", 4, NumKind::Float}, {0xD7, "AN8BN8GN8RN8", 4, NumKind::Float},
        {0xD8, "AS8BS8GS8RS8", 4, NumKind::Sint}, {0xD9, "AU8BU8GU8RU8", 4, NumKind::Uint},
        {0xDA, "R16_G16", 4, NumKind::Float}, {0xDB, "RN16_GN16", 4, NumKind::Float},
        {0xDC, "RS16_GS16", 4, NumKind::Sint}, {0xDD, "RU16_GU16", 4, NumKind::Uint},
        {0xDE, "RF16_GF16", 4, NumKind::Float}, {0xDF, "A2R10G10B10", 4, NumKind::Float},
        {0xE0, "BF10GF11RF11", 4, NumKind::Float}, {0xE3, "RS32", 4, NumKind::Sint},
        {0xE4, "RU32", 4, NumKind::Uint}, {0xE5, "RF32", 4, NumKind::Float},
        {0xE6, "X8R8G8B8", 4, NumKind::Float}, {0xE7, "X8RL8GL8BL8", 4, NumKind::Float},
        {0xE8, "R5G6B5", 2, NumKind::Float}, {0xE9, "A1R5G5B5", 2, NumKind::Float},
        {0xEA, "G8R8", 2, NumKind::Float}, {0xEB, "GN8RN8", 2, NumKind::Float},
        {0xEC, "GS8RS8", 2, NumKind::Sint}, {0xED, "GU8RU8", 2, NumKind::Uint},
        {0xEE, "R16", 2, NumKind::Float}, {0xEF, "RN16", 2, NumKind::Float},
        {0xF0, "RS16", 2, NumKind::Sint}, {0xF1, "RU16", 2, NumKind::Uint},
        {0xF2, "RF16", 2, NumKind::Float}, {0xF3, "R8", 1, NumKind::Float},
        {0xF4, "RN8", 1, NumKind::Float}, {0xF5, "RS8", 1, NumKind::Sint},
        {0xF6, "RU8", 1, NumKind::Uint}, {0xF7, "A8", 1, NumKind::Float}, {0xFD, "Z8R8G8B8", 4, NumKind::Float}, {0xFE, "O8R8G8B8", 4, NumKind::Float}, {0xF9, "X8B8G8R8", 4, NumKind::Float},
        {0xFA, "X8BL8GL8RL8", 4, NumKind::Float}, {0xF8, "X1R5G5B5", 2, NumKind::Float}, {0xFB, "Z1R5G5B5", 2, NumKind::Float}, {0xFC, "O1R5G5B5", 2, NumKind::Float},
    };
    for (const E& e : t) if (e.nv == nv) return {e.nv, e.n, e.b, e.k};
    return {nv, nullptr, 0, NumKind::Float};
}

// SET_VERTEX_ATTRIBUTE_A NUMERICAL_TYPE 29:27: 3 SINT and 4 UINT are integers to the shader.
inline NumKind VertexAttributeKind(u32 attr) {
    const u32 t = (attr >> 27) & 7;
    return t == 3 ? NumKind::Sint : t == 4 ? NumKind::Uint : NumKind::Float;
}

} // namespace nexus::gpu
