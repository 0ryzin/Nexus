// SPDX-License-Identifier: GPL-3.0-or-later
// Builds texture headers (TIC) and samplers (TSC) for tests, field by field at the bit positions
// of NVIDIA's open-gpu-doc clb197tex.h. Original NEXUS code.
#pragma once

#include <bit>
#include <cstdint>

namespace tic_tsc {

struct Words {
    uint32_t w[8] = {};
    Words& Set(uint32_t hi, uint32_t lo, uint32_t v) {
        for (uint32_t b = lo; b <= hi; ++b) {
            const uint32_t bit = (v >> (b - lo)) & 1u;
            w[b / 32] = (w[b / 32] & ~(1u << (b % 32))) | (bit << (b % 32));
        }
        return *this;
    }
};

// A block-linear texture header: COMPONENTS, one data type for all components, R G B A sources.
inline Words BlockLinear(uint32_t components, uint32_t type, uint64_t address, uint32_t width, uint32_t height,
                         uint32_t tex_type = 1, uint32_t block_height_log2 = 0, uint32_t max_mip = 0, uint32_t depth = 1) {
    Words t;
    t.Set(6, 0, components).Set(9, 7, type).Set(12, 10, type).Set(15, 13, type).Set(18, 16, type);
    t.Set(21, 19, 2).Set(24, 22, 3).Set(27, 25, 4).Set(30, 28, 5); // X..W = R G B A
    t.Set(63, 41, static_cast<uint32_t>(address >> 9)).Set(79, 64, static_cast<uint32_t>(address >> 32));
    t.Set(87, 85, 3);                                                // HEADER_VERSION: BLOCKLINEAR
    t.Set(101, 99, block_height_log2);
    t.Set(127, 124, max_mip);
    t.Set(143, 128, width - 1).Set(154, 151, tex_type).Set(175, 160, height - 1).Set(189, 176, depth - 1);
    t.Set(191, 191, 1);                                              // NORMALIZED_COORDS
    t.Set(231, 228, max_mip);                                        // RES_VIEW_MAX_MIP_LEVEL
    return t;
}

// A texture buffer (TEXHEAD_1D): `elements` texels from a byte address.
inline Words Buffer(uint32_t components, uint32_t type, uint64_t address, uint32_t elements) {
    Words t;
    t.Set(6, 0, components).Set(9, 7, type).Set(12, 10, type).Set(15, 13, type).Set(18, 16, type);
    t.Set(21, 19, 2).Set(24, 22, 3).Set(27, 25, 4).Set(30, 28, 5);
    t.Set(63, 32, static_cast<uint32_t>(address)).Set(79, 64, static_cast<uint32_t>(address >> 32));
    t.Set(87, 85, 0);                                                // HEADER_VERSION: ONE_D_BUFFER
    t.Set(111, 96, (elements - 1) >> 16).Set(143, 128, (elements - 1) & 0xFFFF);
    t.Set(154, 151, 6);                                              // TEXTURE_TYPE: ONE_D_BUFFER
    return t;
}

inline Words Pitch(uint32_t components, uint32_t type, uint64_t address, uint32_t width, uint32_t height, uint32_t pitch) {
    Words t;
    t.Set(6, 0, components).Set(9, 7, type).Set(12, 10, type).Set(15, 13, type).Set(18, 16, type);
    t.Set(21, 19, 2).Set(24, 22, 3).Set(27, 25, 4).Set(30, 28, 5);
    t.Set(63, 37, static_cast<uint32_t>(address >> 5)).Set(79, 64, static_cast<uint32_t>(address >> 32));
    t.Set(87, 85, 2);                                                // HEADER_VERSION: PITCH
    t.Set(111, 96, pitch >> 5);
    t.Set(143, 128, width - 1).Set(154, 151, 1).Set(175, 160, height - 1);
    t.Set(191, 191, 1);
    return t;
}

// A sampler: filters (1 point, 2 linear), mip filter (1 none, 2 point, 3 linear), address modes.
inline Words Sampler(uint32_t mag, uint32_t min, uint32_t mip, uint32_t address = 2, uint32_t max_lod_fixed = 0xF00) {
    Words s;
    s.Set(2, 0, address).Set(5, 3, address).Set(8, 6, address);
    s.Set(34, 32, mag).Set(37, 36, min).Set(39, 38, mip);
    s.Set(75, 64, 0).Set(87, 76, max_lod_fixed);
    return s;
}

} // namespace tic_tsc
